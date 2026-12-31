/*
 * bridge_pkg.c — Arch Linux Pacman & AUR (yay@archlinuxcn) RPC backend for /run/robot-bridge/sys.sock
 *
 * Read-only queries run fast in-process (/var/lib/pacman/local scan + pacman/yay subprocesses).
 * Mutating operations (install, remove, upgrade, sync, clean cache, remove orphans, aur_setup)
 * run asynchronously in a serialized background job worker with process-group cancellation,
 * ANSI-stripped line streaming (TOPIC_PKG push events), and replayable log history so Android
 * fold/unfold/recreation never loses live task progress.
 *
 * Note: `yay` intentionally runs as the non-root session user (uid 1000) because `makepkg`
 * forbids root; `pacman` write operations elevate via `sudo -n` (NOPASSWD for wheel/hcg).
 */

#include "bridge.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PACMAN_LOCAL_DIR   "/var/lib/pacman/local"
#define PACMAN_SYNC_DIR    "/var/lib/pacman/sync"
#define PACMAN_LOCK_FILE   "/var/lib/pacman/db.lck"
#define PACMAN_CONF_FILE   "/etc/pacman.conf"
#define AUR_SETUP_SCRIPT   "/usr/bin/robot-archlinuxcn-setup"

#define PKG_MAX_JOB_LINES  4000
#define PKG_MAX_TARGETS    64

typedef struct pkg_repo_entry {
    char name[96];
    char repo[32];
} pkg_repo_entry_t;

typedef struct pkg_local_item {
    char name[96];
    char version[64];
    char desc[256];
    char repo[32];
    uint64_t size;
    int64_t install_date;
    bool is_explicit;
    bool is_foreign;
    bool is_orphan;
} pkg_local_item_t;

typedef struct pkg_search_item {
    char repo[32];
    char name[96];
    char version[64];
    char desc[256];
    bool installed;
    bool is_aur;
    bool out_of_date;
    bool orphaned;
    int votes;
    double popularity;
} pkg_search_item_t;

typedef struct pkg_job_args {
    bridge_ctx_t *ctx;
    uint64_t job_id;
    char action[32];
    char summary[256];
    char **argv;
    int argc;
    bool run_second_yay_clean;
    bool invalidate_repo_cache;
} pkg_job_args_t;

struct bridge_pkg_mgr {
    pthread_mutex_t mu;
    bool has_thread;
    pthread_t worker;

    /* Current / last mutating job state */
    uint64_t next_job_id;
    uint64_t job_id;
    bool running;
    bool cancel_requested;
    pid_t child_pgid;
    char action[32];
    char summary[256];
    char status[24]; /* "idle" | "running" | "succeeded" | "failed" | "cancelled" */
    int exit_code;
    char error[256];

    /* Bounded line ring with monotonic seq numbers */
    char **lines;
    size_t line_count;
    size_t line_cap;
    uint64_t first_seq;
    uint64_t next_seq;

    /* Cached sync repo map (pkg -> repo) invalidated by /var/lib/pacman/sync mtime */
    pthread_mutex_t cache_mu;
    pkg_repo_entry_t *repo_map;
    size_t repo_map_count;
    time_t sync_mtime;
};

/* =========================================================================
 * Validation, String & Subprocess Utilities
 * ========================================================================= */
static bool validate_pkg_name(const char *s) {
    if (!s || !s[0]) return false;
    size_t len = strlen(s);
    if (len == 0 || len >= 128) return false;
    if (!(isalnum((unsigned char)s[0]) || s[0] == '@')) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!(isalnum(c) || c == '@' || c == '.' || c == '_' || c == '+' || c == '-')) {
            return false;
        }
    }
    return true;
}

static bool validate_search_query(const char *s) {
    if (!s || !s[0]) return false;
    size_t len = strlen(s);
    if (len == 0 || len >= 128) return false;
    bool has_non_ws = false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c == 0x7f) return false;
        if (!isspace(c)) has_non_ws = true;
    }
    return has_non_ws;
}

static bool validate_mirror_url(const char *s) {
    if (!s || !s[0]) return false;
    if (strncmp(s, "https://", 8) != 0 && strncmp(s, "http://", 7) != 0) return false;
    size_t len = strlen(s);
    if (len >= 256) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c <= 0x20 || c >= 0x7f || c == '"' || c == '\'' || c == '`' || c == ';' || c == '|') {
            return false;
        }
    }
    return true;
}

static bool str_contains_icase(const char *hay, const char *needle) {
    if (!needle || !needle[0]) return true;
    if (!hay || !hay[0]) return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return true;
    }
    return false;
}

static void strip_ansi_inplace(char *s) {
    if (!s) return;
    char *r = s, *w = s;
    while (*r) {
        if ((unsigned char)*r == 0x1b) {
            r++;
            if (*r == '[') {
                r++;
                while (*r && !((*r >= '@' && *r <= '~'))) r++;
                if (*r) r++;
            } else if (*r == ']') {
                r++;
                while (*r && *r != '\x07') {
                    if (*r == 0x1b && r[1] == '\\') { r++; break; }
                    r++;
                }
                if (*r) r++;
            } else if (*r) {
                r++;
            }
            continue;
        }
        if ((unsigned char)*r < 0x20 && *r != '\t') {
            r++;
            continue;
        }
        *w++ = *r++;
    }
    *w = '\0';
}

static void trim_ws_inplace(char *s) {
    if (!s) return;
    char *start = s;
    while (*start && isspace((unsigned char)*start)) start++;
    size_t len = strlen(start);
    while (len > 0 && isspace((unsigned char)start[len - 1])) len--;
    if (start != s) memmove(s, start, len);
    s[len] = '\0';
}

static int exec_capture_pkg(char *const argv[], char *out, size_t out_sz, int timeout_ms,
                            bool merge_stderr) {
    if (!argv || !argv[0] || !out || out_sz == 0) return -1;
    out[0] = '\0';
    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC | O_NONBLOCK) < 0) return -1;

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        setpgid(0, 0);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            if (!merge_stderr) dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        int fl = fcntl(pfd[1], F_GETFL, 0);
        if (fl >= 0) fcntl(pfd[1], F_SETFL, fl & ~O_NONBLOCK);
        dup2(pfd[1], STDOUT_FILENO);
        if (merge_stderr) dup2(pfd[1], STDERR_FILENO);
        close(pfd[0]);
        close(pfd[1]);
        setenv("LC_ALL", "C", 1);
        setenv("NO_COLOR", "1", 1);
        setenv("TERM", "dumb", 1);
        setenv("GIT_TERMINAL_PROMPT", "0", 1);
        setenv("SUDO_ASKPASS", "/bin/false", 1);
        execvp(argv[0], argv);
        _exit(127);
    }

    close(pfd[1]);
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    size_t total = 0;
    bool timed_out = false;

    for (;;) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        int64_t el = (int64_t)(now.tv_sec - t0.tv_sec) * 1000LL +
                     (int64_t)(now.tv_nsec - t0.tv_nsec) / 1000000LL;
        int rem = timeout_ms - (int)el;
        if (rem <= 0) {
            timed_out = true;
            kill(-pid, SIGTERM);
            usleep(100000);
            kill(-pid, SIGKILL);
            break;
        }
        struct pollfd fds = { .fd = pfd[0], .events = POLLIN, .revents = 0 };
        int pr = poll(&fds, 1, rem > 250 ? 250 : rem);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;
        if (fds.revents & (POLLIN | POLLHUP)) {
            char tmp[8192];
            ssize_t n = read(pfd[0], tmp, sizeof(tmp));
            if (n > 0) {
                size_t avail = (total + 1 < out_sz) ? (out_sz - 1 - total) : 0;
                if (avail > 0) {
                    size_t cp = ((size_t)n < avail) ? (size_t)n : avail;
                    memcpy(out + total, tmp, cp);
                    total += cp;
                }
            } else if (n == 0) {
                break;
            } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                break;
            }
        }
        if (fds.revents & (POLLERR | POLLNVAL)) break;
    }

    out[total] = '\0';
    close(pfd[0]);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    if (timed_out) return -2;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static bool has_binary(const char *path) {
    return access(path, X_OK) == 0;
}

/* =========================================================================
 * Sync Repo Map Cache (pacman -Sl)
 * ========================================================================= */
static int cmp_repo_entry(const void *a, const void *b) {
    return strcmp(((const pkg_repo_entry_t *)a)->name, ((const pkg_repo_entry_t *)b)->name);
}

static time_t get_sync_dir_mtime(void) {
    time_t best = 0;
    struct stat st;
    if (stat(PACMAN_SYNC_DIR, &st) == 0 && st.st_mtime > best) best = st.st_mtime;
    DIR *d = opendir(PACMAN_SYNC_DIR);
    if (!d) return best;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char p[320];
        snprintf(p, sizeof(p), "%s/%s", PACMAN_SYNC_DIR, de->d_name);
        if (stat(p, &st) == 0 && st.st_mtime > best) best = st.st_mtime;
    }
    closedir(d);
    return best;
}

static void refresh_repo_map_locked(bridge_pkg_mgr_t *mgr) {
    time_t mt = get_sync_dir_mtime();
    if (mgr->repo_map && mgr->sync_mtime == mt && mt != 0) return;

    size_t buf_sz = 2 * 1024 * 1024;
    char *buf = malloc(buf_sz);
    if (!buf) return;
    char *argv[] = { "pacman", "-Sl", "--color", "never", NULL };
    int rc = exec_capture_pkg(argv, buf, buf_sz, 8000, false);
    if (rc != 0) {
        free(buf);
        return;
    }

    size_t cap = 4096, count = 0;
    pkg_repo_entry_t *arr = malloc(cap * sizeof(pkg_repo_entry_t));
    if (!arr) {
        free(buf);
        return;
    }

    char *saveptr = NULL;
    for (char *line = strtok_r(buf, "\n", &saveptr); line; line = strtok_r(NULL, "\n", &saveptr)) {
        char repo[32] = {0}, name[96] = {0};
        if (sscanf(line, "%31s %95s", repo, name) == 2 && repo[0] && name[0]) {
            if (count >= cap) {
                size_t ncap = cap * 2;
                pkg_repo_entry_t *narr = realloc(arr, ncap * sizeof(pkg_repo_entry_t));
                if (!narr) break;
                arr = narr;
                cap = ncap;
            }
            snprintf(arr[count].name, sizeof(arr[count].name), "%s", name);
            snprintf(arr[count].repo, sizeof(arr[count].repo), "%s", repo);
            count++;
        }
    }
    free(buf);

    if (count > 1) qsort(arr, count, sizeof(pkg_repo_entry_t), cmp_repo_entry);
    free(mgr->repo_map);
    mgr->repo_map = arr;
    mgr->repo_map_count = count;
    mgr->sync_mtime = mt;
}

static const char *lookup_repo_locked(bridge_pkg_mgr_t *mgr, const char *pkg_name) {
    if (!mgr || !mgr->repo_map || mgr->repo_map_count == 0 || !pkg_name) return NULL;
    pkg_repo_entry_t key;
    snprintf(key.name, sizeof(key.name), "%s", pkg_name);
    pkg_repo_entry_t *found = bsearch(&key, mgr->repo_map, mgr->repo_map_count,
                                      sizeof(pkg_repo_entry_t), cmp_repo_entry);
    return found ? found->repo : NULL;
}

static void invalidate_repo_cache(bridge_pkg_mgr_t *mgr) {
    if (!mgr) return;
    pthread_mutex_lock(&mgr->cache_mu);
    mgr->sync_mtime = 0;
    pthread_mutex_unlock(&mgr->cache_mu);
}

/* =========================================================================
 * Fast String Set (sorted array + bsearch)
 * ========================================================================= */
typedef struct str_set {
    char **items;
    size_t count;
} str_set_t;

static int cmp_str_ptr(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void str_set_free(str_set_t *set) {
    if (!set) return;
    for (size_t i = 0; i < set->count; i++) free(set->items[i]);
    free(set->items);
    set->items = NULL;
    set->count = 0;
}

static bool str_set_contains(const str_set_t *set, const char *name) {
    if (!set || !set->items || set->count == 0 || !name) return false;
    return bsearch(&name, set->items, set->count, sizeof(char *), cmp_str_ptr) != NULL;
}

static void collect_pacman_name_set(char *const argv[], str_set_t *out_set) {
    memset(out_set, 0, sizeof(*out_set));
    char *buf = malloc(262144);
    if (!buf) return;
    int rc = exec_capture_pkg(argv, buf, 262144, 6000, false);
    if (rc != 0 && !buf[0]) {
        free(buf);
        return;
    }
    size_t cap = 64;
    out_set->items = malloc(cap * sizeof(char *));
    if (!out_set->items) {
        free(buf);
        return;
    }
    char *saveptr = NULL;
    for (char *line = strtok_r(buf, "\r\n", &saveptr); line; line = strtok_r(NULL, "\r\n", &saveptr)) {
        trim_ws_inplace(line);
        if (!line[0]) continue;
        if (out_set->count >= cap) {
            size_t ncap = cap * 2;
            char **nitems = realloc(out_set->items, ncap * sizeof(char *));
            if (!nitems) break;
            out_set->items = nitems;
            cap = ncap;
        }
        out_set->items[out_set->count++] = strdup(line);
    }
    free(buf);
    if (out_set->count > 1) {
        qsort(out_set->items, out_set->count, sizeof(char *), cmp_str_ptr);
    }
}

/* =========================================================================
 * Fast Local Pacman DB Scanner (/var/lib/pacman/local/<pkg>/desc)
 * ========================================================================= */
static int cmp_local_item(const void *a, const void *b) {
    return strcasecmp(((const pkg_local_item_t *)a)->name, ((const pkg_local_item_t *)b)->name);
}

static bool parse_local_desc_file(const char *path, pkg_local_item_t *it) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    memset(it, 0, sizeof(*it));
    it->is_explicit = true; /* Pacman omits %REASON% for explicitly installed packages */

    char line[512];
    char section[32] = {0};
    while (fgets(line, sizeof(line), f)) {
        size_t l = strlen(line);
        while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = '\0';
        if (l == 0) {
            section[0] = '\0';
            continue;
        }
        if (line[0] == '%' && l >= 3 && line[l - 1] == '%') {
            snprintf(section, sizeof(section), "%s", line);
            continue;
        }
        if (strcmp(section, "%NAME%") == 0 && !it->name[0]) {
            snprintf(it->name, sizeof(it->name), "%s", line);
        } else if (strcmp(section, "%VERSION%") == 0 && !it->version[0]) {
            snprintf(it->version, sizeof(it->version), "%s", line);
        } else if (strcmp(section, "%DESC%") == 0 && !it->desc[0]) {
            snprintf(it->desc, sizeof(it->desc), "%s", line);
        } else if (strcmp(section, "%SIZE%") == 0) {
            it->size = strtoull(line, NULL, 10);
        } else if (strcmp(section, "%INSTALLDATE%") == 0) {
            it->install_date = strtoll(line, NULL, 10);
        } else if (strcmp(section, "%REASON%") == 0) {
            if (atoi(line) == 1) it->is_explicit = false;
        }
    }
    fclose(f);
    return it->name[0] != '\0';
}

static int scan_local_packages(bridge_pkg_mgr_t *mgr, bool need_repo_map,
                               pkg_local_item_t **out_items) {
    *out_items = NULL;
    DIR *d = opendir(PACMAN_LOCAL_DIR);
    if (!d) return -1;

    str_set_t foreign_set, orphan_set;
    char *qm_argv[] = { "pacman", "-Qmq", NULL };
    char *qdt_argv[] = { "pacman", "-Qdtq", NULL };
    collect_pacman_name_set(qm_argv, &foreign_set);
    collect_pacman_name_set(qdt_argv, &orphan_set);

    if (need_repo_map && mgr) {
        pthread_mutex_lock(&mgr->cache_mu);
        refresh_repo_map_locked(mgr);
    }

    size_t cap = 512, count = 0;
    pkg_local_item_t *items = malloc(cap * sizeof(pkg_local_item_t));
    if (!items) {
        if (need_repo_map && mgr) pthread_mutex_unlock(&mgr->cache_mu);
        str_set_free(&foreign_set);
        str_set_free(&orphan_set);
        closedir(d);
        return -1;
    }

    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        if (strcmp(de->d_name, "ALPM_DB_VERSION") == 0) continue;
        char desc_path[512];
        snprintf(desc_path, sizeof(desc_path), "%s/%s/desc", PACMAN_LOCAL_DIR, de->d_name);
        pkg_local_item_t item;
        if (!parse_local_desc_file(desc_path, &item)) continue;
        item.is_foreign = str_set_contains(&foreign_set, item.name);
        item.is_orphan = str_set_contains(&orphan_set, item.name);
        if (need_repo_map && mgr) {
            const char *r = lookup_repo_locked(mgr, item.name);
            if (r) snprintf(item.repo, sizeof(item.repo), "%s", r);
            else snprintf(item.repo, sizeof(item.repo), "%s", item.is_foreign ? "aur" : "local");
        } else {
            snprintf(item.repo, sizeof(item.repo), "%s", item.is_foreign ? "aur" : "");
        }

        if (count >= cap) {
            size_t ncap = cap * 2;
            pkg_local_item_t *nitems = realloc(items, ncap * sizeof(pkg_local_item_t));
            if (!nitems) break;
            items = nitems;
            cap = ncap;
        }
        items[count++] = item;
    }

    if (need_repo_map && mgr) pthread_mutex_unlock(&mgr->cache_mu);
    closedir(d);
    str_set_free(&foreign_set);
    str_set_free(&orphan_set);

    if (count > 1) qsort(items, count, sizeof(pkg_local_item_t), cmp_local_item);
    *out_items = items;
    return (int)count;
}

/* =========================================================================
 * pacman.conf Repo Inspection
 * ========================================================================= */
static void inspect_pacman_conf(bool *archlinuxcn_configured, sbuf_t *repos_json) {
    *archlinuxcn_configured = false;
    FILE *f = fopen(PACMAN_CONF_FILE, "r");
    if (!f) return;
    char line[256];
    int n = 0;
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p != '[') continue;
        char *end = strchr(p + 1, ']');
        if (!end) continue;
        *end = '\0';
        const char *sec = p + 1;
        if (!sec[0] || strcmp(sec, "options") == 0) continue;
        if (strcmp(sec, "archlinuxcn") == 0) *archlinuxcn_configured = true;
        if (repos_json) {
            if (n > 0) sbuf_append_char(repos_json, ',');
            sbuf_append_json_str(repos_json, sec);
            n++;
        }
    }
    fclose(f);
}

static bool is_local_pkg_installed(const char *pkg_name, char *ver_out, size_t ver_sz) {
    if (ver_out && ver_sz > 0) ver_out[0] = '\0';
    DIR *d = opendir(PACMAN_LOCAL_DIR);
    if (!d) return false;
    size_t nlen = strlen(pkg_name);
    bool found = false;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, pkg_name, nlen) != 0 || de->d_name[nlen] != '-') continue;
        char desc_path[512];
        snprintf(desc_path, sizeof(desc_path), "%s/%s/desc", PACMAN_LOCAL_DIR, de->d_name);
        pkg_local_item_t it;
        if (parse_local_desc_file(desc_path, &it) && strcmp(it.name, pkg_name) == 0) {
            if (ver_out && ver_sz > 0) snprintf(ver_out, ver_sz, "%s", it.version);
            found = true;
            break;
        }
    }
    closedir(d);
    return found;
}

/* =========================================================================
 * Background Streaming Job Engine (pacman / yay / aur_setup)
 * ========================================================================= */
static void job_append_line_and_broadcast(bridge_ctx_t *ctx, uint64_t job_id, const char *raw_line) {
    bridge_pkg_mgr_t *mgr = ctx ? ctx->pkg_mgr : NULL;
    if (!mgr || !raw_line) return;

    char clean[1024];
    snprintf(clean, sizeof(clean), "%s", raw_line);
    strip_ansi_inplace(clean);
    /* Trim trailing whitespace only, keep leading indentation for readability */
    size_t l = strlen(clean);
    while (l > 0 && (clean[l - 1] == '\n' || clean[l - 1] == '\r')) clean[--l] = '\0';
    if (l == 0) return;

    uint64_t seq = 0;
    pthread_mutex_lock(&mgr->mu);
    if (mgr->job_id == job_id) {
        if (mgr->line_count >= PKG_MAX_JOB_LINES) {
            free(mgr->lines[0]);
            memmove(mgr->lines, mgr->lines + 1, (mgr->line_count - 1) * sizeof(char *));
            mgr->line_count--;
            mgr->first_seq++;
        }
        if (mgr->line_count >= mgr->line_cap) {
            size_t ncap = mgr->line_cap ? (mgr->line_cap * 2) : 256;
            if (ncap > PKG_MAX_JOB_LINES) ncap = PKG_MAX_JOB_LINES;
            char **nlines = realloc(mgr->lines, ncap * sizeof(char *));
            if (nlines) {
                mgr->lines = nlines;
                mgr->line_cap = ncap;
            }
        }
        if (mgr->line_count < mgr->line_cap) {
            mgr->lines[mgr->line_count++] = strdup(clean);
        }
        seq = ++mgr->next_seq;
        if (mgr->first_seq == 0) mgr->first_seq = seq;
    }
    pthread_mutex_unlock(&mgr->mu);

    if (seq > 0) {
        sbuf_t ev;
        sbuf_init(&ev, l + 96);
        sbuf_printf(&ev, "{\"event\":\"pkg_job_log\",\"jobId\":%llu,\"seq\":%llu,\"line\":",
                    (unsigned long long)job_id, (unsigned long long)seq);
        sbuf_append_json_str(&ev, clean);
        sbuf_append_char(&ev, '}');
        bridge_broadcast(ctx, BRIDGE_SOCK_SYS, TOPIC_PKG, ev.data);
        sbuf_free(&ev);
    }
}

static int run_streaming_subprocess(bridge_ctx_t *ctx, uint64_t job_id, char *const argv[]) {
    bridge_pkg_mgr_t *mgr = ctx->pkg_mgr;
    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC | O_NONBLOCK) < 0) return -1;

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        setpgid(0, 0);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            close(devnull);
        }
        int fl = fcntl(pfd[1], F_GETFL, 0);
        if (fl >= 0) fcntl(pfd[1], F_SETFL, fl & ~O_NONBLOCK);
        dup2(pfd[1], STDOUT_FILENO);
        dup2(pfd[1], STDERR_FILENO);
        close(pfd[0]);
        close(pfd[1]);
        setenv("NO_COLOR", "1", 1);
        setenv("TERM", "dumb", 1);
        setenv("GIT_TERMINAL_PROMPT", "0", 1);
        setenv("SUDO_ASKPASS", "/bin/false", 1);
        setenv("PACMAN_COLOR", "never", 1);
        execvp(argv[0], argv);
        fprintf(stderr, "Failed to exec %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }

    close(pfd[1]);
    pthread_mutex_lock(&mgr->mu);
    mgr->child_pgid = pid;
    pthread_mutex_unlock(&mgr->mu);

    char line_buf[2048];
    size_t line_len = 0;
    int64_t last_cr_emit_ms = 0;
    bool sigterm_sent = false;
    struct timespec cancel_ts = {0, 0};

    for (;;) {
        bool want_cancel = ctx->stop_requested;
        pthread_mutex_lock(&mgr->mu);
        if (mgr->cancel_requested) want_cancel = true;
        pthread_mutex_unlock(&mgr->mu);

        if (want_cancel) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            if (!sigterm_sent) {
                kill(-pid, SIGINT);
                kill(-pid, SIGTERM);
                cancel_ts = now;
                sigterm_sent = true;
            } else {
                int64_t dt = (int64_t)(now.tv_sec - cancel_ts.tv_sec) * 1000LL +
                             (int64_t)(now.tv_nsec - cancel_ts.tv_nsec) / 1000000LL;
                if (dt > 2500) {
                    kill(-pid, SIGKILL);
                }
            }
        }

        struct pollfd fds = { .fd = pfd[0], .events = POLLIN, .revents = 0 };
        int pr = poll(&fds, 1, 150);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;

        if (fds.revents & (POLLIN | POLLHUP)) {
            char chunk[2048];
            ssize_t n = read(pfd[0], chunk, sizeof(chunk));
            if (n > 0) {
                for (ssize_t i = 0; i < n; i++) {
                    char ch = chunk[i];
                    if (ch == '\n') {
                        line_buf[line_len] = '\0';
                        job_append_line_and_broadcast(ctx, job_id, line_buf);
                        line_len = 0;
                    } else if (ch == '\r') {
                        if (line_len > 0) {
                            struct timespec now;
                            clock_gettime(CLOCK_MONOTONIC, &now);
                            int64_t ms = (int64_t)now.tv_sec * 1000LL + now.tv_nsec / 1000000LL;
                            if (ms - last_cr_emit_ms >= 200) {
                                line_buf[line_len] = '\0';
                                job_append_line_and_broadcast(ctx, job_id, line_buf);
                                last_cr_emit_ms = ms;
                            }
                            line_len = 0;
                        }
                    } else if (line_len + 1 < sizeof(line_buf)) {
                        line_buf[line_len++] = ch;
                    }
                }
            } else if (n == 0) {
                break;
            } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                break;
            }
        }
        if (fds.revents & (POLLERR | POLLNVAL)) break;
    }

    if (line_len > 0) {
        line_buf[line_len] = '\0';
        job_append_line_and_broadcast(ctx, job_id, line_buf);
    }

    close(pfd[0]);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}

    pthread_mutex_lock(&mgr->mu);
    mgr->child_pgid = 0;
    pthread_mutex_unlock(&mgr->mu);

    if (WIFEXITED(st)) return WEXITSTATUS(st);
    if (WIFSIGNALED(st)) return 128 + WTERMSIG(st);
    return -1;
}

static void free_job_args(pkg_job_args_t *a) {
    if (!a) return;
    for (int i = 0; i < a->argc; i++) free(a->argv[i]);
    free(a->argv);
    free(a);
}

static void *pkg_job_thread_main(void *arg) {
    pkg_job_args_t *ja = (pkg_job_args_t *)arg;
    bridge_ctx_t *ctx = ja->ctx;
    bridge_pkg_mgr_t *mgr = ctx->pkg_mgr;

    /* Broadcast started event */
    {
        sbuf_t ev;
        sbuf_init(&ev, 256);
        sbuf_printf(&ev, "{\"event\":\"pkg_job_started\",\"jobId\":%llu,\"action\":",
                    (unsigned long long)ja->job_id);
        sbuf_append_json_str(&ev, ja->action);
        sbuf_append(&ev, ",\"summary\":");
        sbuf_append_json_str(&ev, ja->summary);
        sbuf_append_char(&ev, '}');
        bridge_broadcast(ctx, BRIDGE_SOCK_SYS, TOPIC_PKG, ev.data);
        sbuf_free(&ev);
    }

    int rc = run_streaming_subprocess(ctx, ja->job_id, ja->argv);

    if (rc == 0 && ja->run_second_yay_clean && has_binary("/usr/bin/yay")) {
        bool cancelled = false;
        pthread_mutex_lock(&mgr->mu);
        cancelled = mgr->cancel_requested;
        pthread_mutex_unlock(&mgr->mu);
        if (!cancelled) {
            job_append_line_and_broadcast(ctx, ja->job_id, "==> Cleaning AUR build cache (yay -Sc)...");
            char *yargv[] = {
                "yay", "-Sc", "--noconfirm", "--aur", "--color", "never",
                "--sudo=/usr/bin/sudo", "--sudoflags=-n", NULL
            };
            (void)run_streaming_subprocess(ctx, ja->job_id, yargv);
        }
    }

    if (ja->invalidate_repo_cache) {
        invalidate_repo_cache(mgr);
    }

    const char *final_status = "failed";
    char err_msg[256] = {0};
    pthread_mutex_lock(&mgr->mu);
    if (mgr->cancel_requested) {
        final_status = "cancelled";
        snprintf(err_msg, sizeof(err_msg), "cancelled by user");
    } else if (rc == 0) {
        final_status = "succeeded";
    } else {
        final_status = "failed";
        snprintf(err_msg, sizeof(err_msg), "exited with status %d", rc);
    }
    mgr->running = false;
    mgr->exit_code = rc;
    snprintf(mgr->status, sizeof(mgr->status), "%s", final_status);
    snprintf(mgr->error, sizeof(mgr->error), "%s", err_msg);
    pthread_mutex_unlock(&mgr->mu);

    sbuf_t ev;
    sbuf_init(&ev, 256);
    sbuf_printf(&ev, "{\"event\":\"pkg_job_finished\",\"jobId\":%llu,\"status\":",
                (unsigned long long)ja->job_id);
    sbuf_append_json_str(&ev, final_status);
    sbuf_printf(&ev, ",\"exitCode\":%d,\"error\":", rc);
    sbuf_append_json_str(&ev, err_msg);
    sbuf_append_char(&ev, '}');
    bridge_broadcast(ctx, BRIDGE_SOCK_SYS, TOPIC_PKG, ev.data);
    sbuf_free(&ev);

    free_job_args(ja);
    return NULL;
}

static bool start_pkg_job(bridge_ctx_t *ctx, const char *action, const char *summary,
                          char **argv_owned, int argc, bool run_second_yay_clean,
                          bool invalidate_cache, uint64_t *out_job_id,
                          char *err_out, size_t err_sz) {
    bridge_pkg_mgr_t *mgr = ctx->pkg_mgr;
    if (!mgr) {
        snprintf(err_out, err_sz, "package manager uninitialized");
        return false;
    }

    pthread_mutex_lock(&mgr->mu);
    if (mgr->running) {
        pthread_mutex_unlock(&mgr->mu);
        snprintf(err_out, err_sz, "another package task is already running");
        return false;
    }
    if (mgr->has_thread) {
        pthread_t prev = mgr->worker;
        mgr->has_thread = false;
        pthread_mutex_unlock(&mgr->mu);
        pthread_join(prev, NULL);
        pthread_mutex_lock(&mgr->mu);
        if (mgr->running) {
            pthread_mutex_unlock(&mgr->mu);
            snprintf(err_out, err_sz, "another package task is already running");
            return false;
        }
    }

    /* Reset log ring for new job */
    for (size_t i = 0; i < mgr->line_count; i++) free(mgr->lines[i]);
    mgr->line_count = 0;
    mgr->first_seq = 0;
    mgr->next_seq = 0;

    mgr->job_id = ++mgr->next_job_id;
    mgr->running = true;
    mgr->cancel_requested = false;
    mgr->child_pgid = 0;
    mgr->exit_code = 0;
    mgr->error[0] = '\0';
    snprintf(mgr->action, sizeof(mgr->action), "%s", action);
    snprintf(mgr->summary, sizeof(mgr->summary), "%s", summary);
    snprintf(mgr->status, sizeof(mgr->status), "running");

    pkg_job_args_t *ja = calloc(1, sizeof(*ja));
    if (!ja) {
        mgr->running = false;
        snprintf(mgr->status, sizeof(mgr->status), "failed");
        pthread_mutex_unlock(&mgr->mu);
        snprintf(err_out, err_sz, "out of memory");
        return false;
    }
    ja->ctx = ctx;
    ja->job_id = mgr->job_id;
    snprintf(ja->action, sizeof(ja->action), "%s", action);
    snprintf(ja->summary, sizeof(ja->summary), "%s", summary);
    ja->argv = argv_owned;
    ja->argc = argc;
    ja->run_second_yay_clean = run_second_yay_clean;
    ja->invalidate_repo_cache = invalidate_cache;

    if (pthread_create(&mgr->worker, NULL, pkg_job_thread_main, ja) != 0) {
        mgr->running = false;
        snprintf(mgr->status, sizeof(mgr->status), "failed");
        pthread_mutex_unlock(&mgr->mu);
        free(ja);
        snprintf(err_out, err_sz, "failed to start job thread");
        return false;
    }
    mgr->has_thread = true;
    *out_job_id = mgr->job_id;
    pthread_mutex_unlock(&mgr->mu);
    return true;
}

static void append_job_summary_fields(sbuf_t *sb, bridge_pkg_mgr_t *mgr, uint64_t since_seq,
                                      bool include_lines) {
    sbuf_printf(sb, "\"jobId\":%llu,\"running\":%s,\"action\":",
                (unsigned long long)mgr->job_id, mgr->running ? "true" : "false");
    sbuf_append_json_str(sb, mgr->action);
    sbuf_append(sb, ",\"summary\":");
    sbuf_append_json_str(sb, mgr->summary);
    sbuf_append(sb, ",\"status\":");
    sbuf_append_json_str(sb, mgr->status);
    sbuf_printf(sb, ",\"exitCode\":%d,\"error\":", mgr->exit_code);
    sbuf_append_json_str(sb, mgr->error);
    sbuf_printf(sb, ",\"firstSeq\":%llu,\"lastSeq\":%llu",
                (unsigned long long)mgr->first_seq, (unsigned long long)mgr->next_seq);

    if (include_lines) {
        sbuf_append(sb, ",\"lines\":[");
        int emitted = 0;
        size_t max_bytes = BRIDGE_MAX_LINE - 4096;
        for (size_t i = 0; i < mgr->line_count; i++) {
            uint64_t seq = mgr->first_seq + (uint64_t)i;
            if (seq <= since_seq) continue;
            if (sb->len > max_bytes) break;
            if (emitted > 0) sbuf_append_char(sb, ',');
            sbuf_printf(sb, "{\"seq\":%llu,\"line\":", (unsigned long long)seq);
            sbuf_append_json_str(sb, mgr->lines[i]);
            sbuf_append_char(sb, '}');
            emitted++;
        }
        sbuf_append_char(sb, ']');
    }
}

/* =========================================================================
 * Search Parser (pacman -Ss & yay -Ssa)
 * ========================================================================= */
static void parse_search_output(char *buf, bool is_aur, pkg_search_item_t **items_p,
                                size_t *count_p, size_t *cap_p, size_t max_add) {
    size_t added = 0;
    char *p = buf;
    while (*p && added < max_add) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        char *header = p;
        p = nl ? (nl + 1) : (p + strlen(p));

        if (!header[0] || isspace((unsigned char)header[0])) continue;
        char *slash = strchr(header, '/');
        if (!slash) continue;

        /* Peek next indented line for description */
        char desc[256] = {0};
        if (*p && (*p == ' ' || *p == '\t')) {
            char *dnl = strchr(p, '\n');
            if (dnl) *dnl = '\0';
            char *dp = p;
            while (*dp == ' ' || *dp == '\t') dp++;
            snprintf(desc, sizeof(desc), "%s", dp);
            trim_ws_inplace(desc);
            p = dnl ? (dnl + 1) : (p + strlen(p));
        }

        pkg_search_item_t it;
        memset(&it, 0, sizeof(it));
        it.is_aur = is_aur;
        size_t rlen = (size_t)(slash - header);
        if (rlen >= sizeof(it.repo)) rlen = sizeof(it.repo) - 1;
        memcpy(it.repo, header, rlen);
        it.repo[rlen] = '\0';

        char *rest = slash + 1;
        char *sp1 = rest;
        while (*sp1 && !isspace((unsigned char)*sp1)) sp1++;
        size_t nlen = (size_t)(sp1 - rest);
        if (nlen == 0 || nlen >= sizeof(it.name)) continue;
        memcpy(it.name, rest, nlen);
        it.name[nlen] = '\0';

        while (*sp1 && isspace((unsigned char)*sp1)) sp1++;
        char *sp2 = sp1;
        while (*sp2 && !isspace((unsigned char)*sp2)) sp2++;
        size_t vlen = (size_t)(sp2 - sp1);
        if (vlen >= sizeof(it.version)) vlen = sizeof(it.version) - 1;
        memcpy(it.version, sp1, vlen);
        it.version[vlen] = '\0';

        const char *meta = sp2;
        if (strstr(meta, "[installed") != NULL || strstr(meta, "(Installed") != NULL) {
            it.installed = true;
        }
        if (strstr(meta, "Out-of-date") != NULL || strstr(meta, "Out Of Date") != NULL) {
            it.out_of_date = true;
        }
        if (strstr(meta, "(Orphaned)") != NULL) {
            it.orphaned = true;
        }
        if (is_aur) {
            /* Format: "(+123 4.56)" */
            const char *plus = strstr(meta, "(+");
            if (plus) {
                int votes = 0;
                double pop = 0.0;
                if (sscanf(plus + 2, "%d %lf", &votes, &pop) >= 1) {
                    it.votes = votes;
                    it.popularity = pop;
                }
            }
        }
        snprintf(it.desc, sizeof(it.desc), "%s", desc);

        /* Skip duplicate already added from official repos */
        bool dup = false;
        for (size_t k = 0; k < *count_p; k++) {
            if (strcmp((*items_p)[k].name, it.name) == 0 && (*items_p)[k].is_aur == it.is_aur) {
                dup = true;
                break;
            }
        }
        if (dup) continue;

        if (*count_p >= *cap_p) {
            size_t ncap = (*cap_p) ? (*cap_p * 2) : 64;
            pkg_search_item_t *narr = realloc(*items_p, ncap * sizeof(pkg_search_item_t));
            if (!narr) break;
            *items_p = narr;
            *cap_p = ncap;
        }
        (*items_p)[(*count_p)++] = it;
        added++;
    }
}

static char g_search_sort_needle[128];

static int score_search_match(const pkg_search_item_t *it) {
    if (strcasecmp(it->name, g_search_sort_needle) == 0) return 0;
    size_t nlen = strlen(g_search_sort_needle);
    if (nlen > 0 && strncasecmp(it->name, g_search_sort_needle, nlen) == 0) return 1;
    if (str_contains_icase(it->name, g_search_sort_needle)) return 2;
    return 3;
}

static int cmp_search_item(const void *a, const void *b) {
    const pkg_search_item_t *pa = (const pkg_search_item_t *)a;
    const pkg_search_item_t *pb = (const pkg_search_item_t *)b;
    int sa = score_search_match(pa);
    int sb = score_search_match(pb);
    if (sa != sb) return sa - sb;
    if (pa->is_aur != pb->is_aur) return pa->is_aur ? 1 : -1;
    if (pa->is_aur && pb->is_aur) {
        if (pa->popularity != pb->popularity) return (pb->popularity > pa->popularity) ? 1 : -1;
        if (pa->votes != pb->votes) return pb->votes - pa->votes;
    }
    return strcasecmp(pa->name, pb->name);
}

/* =========================================================================
 * Unified pacman -Qi / -Si / yay -Sia Stanza Parser
 * ========================================================================= */
typedef struct pkg_info_fields {
    bool found;
    char repository[64];
    char name[96];
    char version[64];
    char description[512];
    char architecture[32];
    char url[256];
    char aur_url[256];
    char licenses[256];
    char groups[256];
    char provides[512];
    char depends_on[1024];
    char make_deps[1024];
    char opt_deps[1024];
    char required_by[1024];
    char optional_for[512];
    char conflicts[512];
    char replaces[512];
    char download_size[64];
    char installed_size[64];
    char packager[128];
    char maintainer[128];
    char build_date[64];
    char install_date[64];
    char install_reason[128];
    char votes[32];
    char popularity[32];
    char out_of_date[64];
} pkg_info_fields_t;

static void store_info_kv(pkg_info_fields_t *f, const char *key, const char *val) {
    if (!key[0] || !val) return;
    if (strcmp(val, "None") == 0) val = "";

    char *dst = NULL;
    size_t dst_sz = 0;
    bool join_nl = false;

    if (strcmp(key, "Repository") == 0) { dst = f->repository; dst_sz = sizeof(f->repository); }
    else if (strcmp(key, "Name") == 0) { dst = f->name; dst_sz = sizeof(f->name); }
    else if (strcmp(key, "Version") == 0) { dst = f->version; dst_sz = sizeof(f->version); }
    else if (strcmp(key, "Description") == 0) { dst = f->description; dst_sz = sizeof(f->description); }
    else if (strcmp(key, "Architecture") == 0) { dst = f->architecture; dst_sz = sizeof(f->architecture); }
    else if (strcmp(key, "URL") == 0) { dst = f->url; dst_sz = sizeof(f->url); }
    else if (strcmp(key, "AUR URL") == 0) { dst = f->aur_url; dst_sz = sizeof(f->aur_url); }
    else if (strcmp(key, "Licenses") == 0) { dst = f->licenses; dst_sz = sizeof(f->licenses); }
    else if (strcmp(key, "Groups") == 0) { dst = f->groups; dst_sz = sizeof(f->groups); }
    else if (strcmp(key, "Provides") == 0) { dst = f->provides; dst_sz = sizeof(f->provides); }
    else if (strcmp(key, "Depends On") == 0) { dst = f->depends_on; dst_sz = sizeof(f->depends_on); }
    else if (strcmp(key, "Make Deps") == 0) { dst = f->make_deps; dst_sz = sizeof(f->make_deps); }
    else if (strcmp(key, "Optional Deps") == 0) { dst = f->opt_deps; dst_sz = sizeof(f->opt_deps); join_nl = true; }
    else if (strcmp(key, "Required By") == 0) { dst = f->required_by; dst_sz = sizeof(f->required_by); }
    else if (strcmp(key, "Optional For") == 0) { dst = f->optional_for; dst_sz = sizeof(f->optional_for); }
    else if (strcmp(key, "Conflicts With") == 0) { dst = f->conflicts; dst_sz = sizeof(f->conflicts); }
    else if (strcmp(key, "Replaces") == 0) { dst = f->replaces; dst_sz = sizeof(f->replaces); }
    else if (strcmp(key, "Download Size") == 0) { dst = f->download_size; dst_sz = sizeof(f->download_size); }
    else if (strcmp(key, "Installed Size") == 0) { dst = f->installed_size; dst_sz = sizeof(f->installed_size); }
    else if (strcmp(key, "Packager") == 0) { dst = f->packager; dst_sz = sizeof(f->packager); }
    else if (strcmp(key, "Maintainer") == 0) { dst = f->maintainer; dst_sz = sizeof(f->maintainer); }
    else if (strcmp(key, "Build Date") == 0) { dst = f->build_date; dst_sz = sizeof(f->build_date); }
    else if (strcmp(key, "Install Date") == 0) { dst = f->install_date; dst_sz = sizeof(f->install_date); }
    else if (strcmp(key, "Install Reason") == 0) { dst = f->install_reason; dst_sz = sizeof(f->install_reason); }
    else if (strcmp(key, "Votes") == 0) { dst = f->votes; dst_sz = sizeof(f->votes); }
    else if (strcmp(key, "Popularity") == 0) { dst = f->popularity; dst_sz = sizeof(f->popularity); }
    else if (strcmp(key, "Out-of-date") == 0 || strcmp(key, "Out Of Date") == 0) {
        dst = f->out_of_date; dst_sz = sizeof(f->out_of_date);
    }

    if (!dst || !val[0]) return;
    if (!dst[0]) {
        snprintf(dst, dst_sz, "%s", val);
    } else {
        size_t cur = strlen(dst);
        if (cur + 2 < dst_sz) {
            snprintf(dst + cur, dst_sz - cur, "%s%s", join_nl ? "\n" : " ", val);
        }
    }
}

static void parse_pacman_info_stanza(char *buf, pkg_info_fields_t *f) {
    memset(f, 0, sizeof(*f));
    char cur_key[64] = {0};
    char *saveptr = NULL;
    for (char *line = strtok_r(buf, "\n", &saveptr); line; line = strtok_r(NULL, "\n", &saveptr)) {
        strip_ansi_inplace(line);
        if (line[0] == '\0') {
            if (f->name[0]) break; /* Stop after first package stanza */
            continue;
        }
        if (line[0] == ' ' || line[0] == '\t') {
            if (cur_key[0]) {
                trim_ws_inplace(line);
                if (line[0]) store_info_kv(f, cur_key, line);
            }
            continue;
        }
        char *colon = strstr(line, " : ");
        if (!colon) colon = strchr(line, ':');
        if (!colon) continue;
        size_t klen = (size_t)(colon - line);
        if (klen >= sizeof(cur_key)) klen = sizeof(cur_key) - 1;
        memcpy(cur_key, line, klen);
        cur_key[klen] = '\0';
        trim_ws_inplace(cur_key);

        char *val = colon + 1;
        while (*val == ' ' || *val == '\t') val++;
        trim_ws_inplace(val);
        store_info_kv(f, cur_key, val);
    }
    f->found = (f->name[0] != '\0');
}

static void append_space_tokens_json_array(sbuf_t *sb, const char *s) {
    sbuf_append_char(sb, '[');
    if (s && s[0]) {
        char copy[1024];
        snprintf(copy, sizeof(copy), "%s", s);
        bool first = true;
        char *saveptr = NULL;
        for (char *tok = strtok_r(copy, " \t", &saveptr); tok; tok = strtok_r(NULL, " \t", &saveptr)) {
            if (!tok[0]) continue;
            if (!first) sbuf_append_char(sb, ',');
            first = false;
            sbuf_append_json_str(sb, tok);
        }
    }
    sbuf_append_char(sb, ']');
}

/* =========================================================================
 * Lifecycle Init & Shutdown
 * ========================================================================= */
bool bridge_pkg_init(bridge_ctx_t *ctx) {
    if (!ctx) return false;
    bridge_pkg_mgr_t *mgr = calloc(1, sizeof(*mgr));
    if (!mgr) return false;
    pthread_mutex_init(&mgr->mu, NULL);
    pthread_mutex_init(&mgr->cache_mu, NULL);
    snprintf(mgr->status, sizeof(mgr->status), "idle");
    ctx->pkg_mgr = mgr;
    return true;
}

void bridge_pkg_shutdown(bridge_ctx_t *ctx) {
    if (!ctx || !ctx->pkg_mgr) return;
    bridge_pkg_mgr_t *mgr = ctx->pkg_mgr;

    pthread_mutex_lock(&mgr->mu);
    mgr->cancel_requested = true;
    pid_t pgid = mgr->child_pgid;
    bool joinable = mgr->has_thread;
    pthread_t th = mgr->worker;
    mgr->has_thread = false;
    pthread_mutex_unlock(&mgr->mu);

    if (pgid > 0) {
        kill(-pgid, SIGTERM);
    }
    if (joinable) {
        pthread_join(th, NULL);
    }

    for (size_t i = 0; i < mgr->line_count; i++) free(mgr->lines[i]);
    free(mgr->lines);
    free(mgr->repo_map);
    pthread_mutex_destroy(&mgr->cache_mu);
    pthread_mutex_destroy(&mgr->mu);
    free(mgr);
    ctx->pkg_mgr = NULL;
}

/* =========================================================================
 * Helper to Check If All Target Packages Exist in Official Sync Repos
 * ========================================================================= */
static bool all_packages_in_sync_repos(bridge_pkg_mgr_t *mgr, char *const *pkgs, int count) {
    if (!mgr || count <= 0) return false;
    pthread_mutex_lock(&mgr->cache_mu);
    refresh_repo_map_locked(mgr);
    bool all_found = (mgr->repo_map_count > 0);
    for (int i = 0; i < count && all_found; i++) {
        if (!lookup_repo_locked(mgr, pkgs[i])) {
            all_found = false;
        }
    }
    pthread_mutex_unlock(&mgr->cache_mu);
    return all_found;
}

/* =========================================================================
 * Command Dispatcher (pkg_* on sys.sock)
 * ========================================================================= */
bool bridge_pkg_handle(bridge_ctx_t *ctx, bridge_client_t *c, int64_t id,
                       const char *cmd, const char *req_json) {
    bridge_pkg_mgr_t *mgr = ctx->pkg_mgr;

    if (strcmp(cmd, "pkg_status") == 0) {
        bool pacman_ok = has_binary("/usr/bin/pacman");
        bool yay_ok = has_binary("/usr/bin/yay");
        bool archlinuxcn_cfg = false;
        sbuf_t repos_sb;
        sbuf_init(&repos_sb, 128);
        inspect_pacman_conf(&archlinuxcn_cfg, &repos_sb);

        char pacman_ver[64] = {0}, yay_ver[64] = {0}, kr_ver[64] = {0};
        is_local_pkg_installed("pacman", pacman_ver, sizeof(pacman_ver));
        is_local_pkg_installed("yay", yay_ver, sizeof(yay_ver));
        bool kr_installed = is_local_pkg_installed("archlinuxcn-keyring", kr_ver, sizeof(kr_ver));
        bool db_locked = (access(PACMAN_LOCK_FILE, F_OK) == 0);

        pkg_local_item_t *items = NULL;
        int total = scan_local_packages(mgr, false, &items);
        int exp_n = 0, foreign_n = 0, orphan_n = 0;
        if (total > 0 && items) {
            for (int i = 0; i < total; i++) {
                if (items[i].is_explicit) exp_n++;
                if (items[i].is_foreign) foreign_n++;
                if (items[i].is_orphan) orphan_n++;
            }
        }
        free(items);

        sbuf_t sb;
        sbuf_init(&sb, 1024);
        sbuf_printf(&sb,
                    "\"pacmanAvailable\":%s,\"pacmanVersion\":",
                    pacman_ok ? "true" : "false");
        sbuf_append_json_str(&sb, pacman_ver);
        sbuf_printf(&sb, ",\"yayAvailable\":%s,\"yayVersion\":",
                    yay_ok ? "true" : "false");
        sbuf_append_json_str(&sb, yay_ver);
        sbuf_printf(&sb,
                    ",\"archlinuxcnConfigured\":%s,\"archlinuxcnKeyringInstalled\":%s"
                    ",\"dbLocked\":%s,\"installedCount\":%d,\"explicitCount\":%d"
                    ",\"foreignCount\":%d,\"orphanCount\":%d,\"repos\":[",
                    archlinuxcn_cfg ? "true" : "false",
                    kr_installed ? "true" : "false",
                    db_locked ? "true" : "false",
                    total > 0 ? total : 0, exp_n, foreign_n, orphan_n);
        if (repos_sb.len > 0) sbuf_append_n(&sb, repos_sb.data, repos_sb.len);
        sbuf_append(&sb, "]");
        sbuf_free(&repos_sb);

        if (mgr) {
            pthread_mutex_lock(&mgr->mu);
            sbuf_append(&sb, ",\"activeJob\":{");
            append_job_summary_fields(&sb, mgr, 0, false);
            sbuf_append_char(&sb, '}');
            pthread_mutex_unlock(&mgr->mu);
        }

        bridge_client_send_ok(c, id, sb.data);
        sbuf_free(&sb);
        return true;
    }

    if (strcmp(cmd, "pkg_list") == 0) {
        char filter[32] = "all";
        char query[128] = {0};
        int offset = 0, limit = 150;
        json_get_string(req_json, "filter", filter, sizeof(filter));
        json_get_string(req_json, "query", query, sizeof(query));
        json_get_int(req_json, "offset", &offset);
        json_get_int(req_json, "limit", &limit);
        if (offset < 0) offset = 0;
        if (limit <= 0 || limit > 500) limit = 150;

        pkg_local_item_t *items = NULL;
        int n = scan_local_packages(mgr, true, &items);
        if (n < 0) {
            bridge_client_send_err(c, id, "failed to read pacman local db");
            return true;
        }

        int matched = 0, sent = 0;
        bool has_more = false;
        size_t max_bytes = BRIDGE_MAX_LINE - 4096;
        sbuf_t arr;
        sbuf_init(&arr, 8192);

        for (int i = 0; i < n; i++) {
            bool ok_filter = true;
            if (strcmp(filter, "explicit") == 0) ok_filter = items[i].is_explicit;
            else if (strcmp(filter, "aur") == 0 || strcmp(filter, "foreign") == 0) ok_filter = items[i].is_foreign;
            else if (strcmp(filter, "orphans") == 0) ok_filter = items[i].is_orphan;
            if (!ok_filter) continue;

            if (query[0] &&
                !str_contains_icase(items[i].name, query) &&
                !str_contains_icase(items[i].desc, query)) {
                continue;
            }

            int idx = matched++;
            if (idx < offset) continue;
            if (sent >= limit) {
                has_more = true;
                continue;
            }

            sbuf_t entry;
            sbuf_init(&entry, 320);
            if (sent > 0) sbuf_append_char(&entry, ',');
            sbuf_append(&entry, "{\"name\":");
            sbuf_append_json_str(&entry, items[i].name);
            sbuf_append(&entry, ",\"version\":");
            sbuf_append_json_str(&entry, items[i].version);
            sbuf_append(&entry, ",\"description\":");
            sbuf_append_json_str(&entry, items[i].desc);
            sbuf_append(&entry, ",\"repo\":");
            sbuf_append_json_str(&entry, items[i].repo);
            sbuf_printf(&entry,
                        ",\"sizeBytes\":%llu,\"installDate\":%lld"
                        ",\"explicit\":%s,\"foreign\":%s,\"orphan\":%s,\"installed\":true}",
                        (unsigned long long)items[i].size,
                        (long long)items[i].install_date,
                        items[i].is_explicit ? "true" : "false",
                        items[i].is_foreign ? "true" : "false",
                        items[i].is_orphan ? "true" : "false");

            if (sent > 0 && arr.len + entry.len + 256 > max_bytes) {
                sbuf_free(&entry);
                has_more = true;
                continue;
            }
            sbuf_append_n(&arr, entry.data, entry.len);
            sbuf_free(&entry);
            sent++;
        }
        free(items);

        sbuf_t sb;
        sbuf_init(&sb, arr.len + 160);
        sbuf_printf(&sb, "\"total\":%d,\"offset\":%d,\"hasMore\":%s,\"packages\":[",
                    matched, offset, has_more ? "true" : "false");
        sbuf_append_n(&sb, arr.data, arr.len);
        sbuf_append_char(&sb, ']');
        sbuf_free(&arr);
        bridge_client_send_ok(c, id, sb.data);
        sbuf_free(&sb);
        return true;
    }

    if (strcmp(cmd, "pkg_search") == 0) {
        char query[128] = {0};
        char source[16] = "all";
        int limit = 80;
        json_get_string(req_json, "query", query, sizeof(query));
        json_get_string(req_json, "source", source, sizeof(source));
        json_get_int(req_json, "limit", &limit);
        trim_ws_inplace(query);
        if (!validate_search_query(query)) {
            bridge_client_send_err(c, id, "invalid search query");
            return true;
        }
        if (limit <= 0 || limit > 200) limit = 80;

        bool do_repo = (strcmp(source, "all") == 0 || strcmp(source, "repo") == 0);
        bool do_aur = (strcmp(source, "all") == 0 || strcmp(source, "aur") == 0);
        bool yay_ok = has_binary("/usr/bin/yay");
        bool yay_missing = false;

        pkg_search_item_t *results = NULL;
        size_t res_count = 0, res_cap = 0;

        if (do_repo) {
            char *buf = malloc(524288);
            if (buf) {
                char *argv[] = { "pacman", "-Ss", "--color", "never", "--", query, NULL };
                int rc = exec_capture_pkg(argv, buf, 524288, 10000, false);
                if (rc == 0 && buf[0]) {
                    parse_search_output(buf, false, &results, &res_count, &res_cap, (size_t)limit);
                }
                free(buf);
            }
        }

        if (do_aur) {
            if (!yay_ok) {
                yay_missing = true;
            } else {
                char *buf = malloc(524288);
                if (buf) {
                    char *argv[] = {
                        "yay", "-Ssa", "--color", "never", "--topdown", "--", query, NULL
                    };
                    int rc = exec_capture_pkg(argv, buf, 524288, 20000, false);
                    if (rc == 0 && buf[0]) {
                        parse_search_output(buf, true, &results, &res_count, &res_cap, (size_t)limit);
                    }
                    free(buf);
                }
            }
        }

        /* Sort relevance cleanly (protect global needle under cache_mu) */
        if (res_count > 1 && mgr) {
            pthread_mutex_lock(&mgr->cache_mu);
            snprintf(g_search_sort_needle, sizeof(g_search_sort_needle), "%s", query);
            qsort(results, res_count, sizeof(pkg_search_item_t), cmp_search_item);
            pthread_mutex_unlock(&mgr->cache_mu);
        }

        size_t out_n = (res_count > (size_t)limit) ? (size_t)limit : res_count;
        size_t max_bytes = BRIDGE_MAX_LINE - 4096;
        sbuf_t arr;
        sbuf_init(&arr, 4096);
        size_t emitted = 0;

        for (size_t i = 0; i < out_n; i++) {
            sbuf_t entry;
            sbuf_init(&entry, 320);
            if (emitted > 0) sbuf_append_char(&entry, ',');
            sbuf_append(&entry, "{\"name\":");
            sbuf_append_json_str(&entry, results[i].name);
            sbuf_append(&entry, ",\"repo\":");
            sbuf_append_json_str(&entry, results[i].repo);
            sbuf_append(&entry, ",\"version\":");
            sbuf_append_json_str(&entry, results[i].version);
            sbuf_append(&entry, ",\"description\":");
            sbuf_append_json_str(&entry, results[i].desc);
            sbuf_printf(&entry,
                        ",\"installed\":%s,\"isAur\":%s,\"outOfDate\":%s,\"orphaned\":%s"
                        ",\"votes\":%d,\"popularity\":%.2f}",
                        results[i].installed ? "true" : "false",
                        results[i].is_aur ? "true" : "false",
                        results[i].out_of_date ? "true" : "false",
                        results[i].orphaned ? "true" : "false",
                        results[i].votes, results[i].popularity);
            if (emitted > 0 && arr.len + entry.len + 256 > max_bytes) {
                sbuf_free(&entry);
                break;
            }
            sbuf_append_n(&arr, entry.data, entry.len);
            sbuf_free(&entry);
            emitted++;
        }
        free(results);

        sbuf_t sb;
        sbuf_init(&sb, arr.len + 160);
        sbuf_printf(&sb, "\"total\":%zu,\"yayAvailable\":%s,\"yayMissing\":%s,\"packages\":[",
                    emitted, yay_ok ? "true" : "false", yay_missing ? "true" : "false");
        sbuf_append_n(&sb, arr.data, arr.len);
        sbuf_append_char(&sb, ']');
        sbuf_free(&arr);
        bridge_client_send_ok(c, id, sb.data);
        sbuf_free(&sb);
        return true;
    }

    if (strcmp(cmd, "pkg_info") == 0) {
        char name[128] = {0};
        char source[16] = "auto";
        bool include_files = false;
        json_get_string(req_json, "name", name, sizeof(name));
        json_get_string(req_json, "source", source, sizeof(source));
        json_get_bool(req_json, "includeFiles", &include_files);
        if (!validate_pkg_name(name)) {
            bridge_client_send_err(c, id, "invalid package name");
            return true;
        }

        pkg_info_fields_t local_f, remote_f;
        memset(&local_f, 0, sizeof(local_f));
        memset(&remote_f, 0, sizeof(remote_f));

        char *buf = malloc(65536);
        if (!buf) {
            bridge_client_send_err(c, id, "out of memory");
            return true;
        }

        /* 1. Local installed info */
        {
            char *argv[] = { "pacman", "-Qi", "--color", "never", "--", name, NULL };
            if (exec_capture_pkg(argv, buf, 65536, 5000, false) == 0 && buf[0]) {
                parse_pacman_info_stanza(buf, &local_f);
            }
        }

        /* 2. Official sync repo info (unless explicitly AUR) */
        bool is_aur = false;
        if (strcmp(source, "aur") != 0 && strcmp(source, "local") != 0) {
            char *argv[] = { "pacman", "-Si", "--color", "never", "--", name, NULL };
            if (exec_capture_pkg(argv, buf, 65536, 5000, false) == 0 && buf[0]) {
                parse_pacman_info_stanza(buf, &remote_f);
            }
        }

        /* 3. AUR info via yay -Sia when not in sync repos (or requested) */
        if (!remote_f.found && strcmp(source, "repo") != 0 && strcmp(source, "local") != 0 &&
            has_binary("/usr/bin/yay")) {
            char *argv[] = { "yay", "-Sia", "--color", "never", "--", name, NULL };
            if (exec_capture_pkg(argv, buf, 65536, 15000, false) == 0 && buf[0]) {
                parse_pacman_info_stanza(buf, &remote_f);
                if (remote_f.found) {
                    is_aur = true;
                    if (!remote_f.repository[0]) snprintf(remote_f.repository, sizeof(remote_f.repository), "aur");
                }
            }
        }
        free(buf);

        if (!local_f.found && !remote_f.found) {
            bridge_client_send_err(c, id, "package not found");
            return true;
        }

        const pkg_info_fields_t *pri = local_f.found ? &local_f : &remote_f;
        const pkg_info_fields_t *sec = local_f.found ? &remote_f : &local_f;

        const char *repo = remote_f.repository[0] ? remote_f.repository : (is_aur ? "aur" : "local");
        const char *desc = pri->description[0] ? pri->description : sec->description;
        const char *url = pri->url[0] ? pri->url : sec->url;
        const char *licenses = pri->licenses[0] ? pri->licenses : sec->licenses;
        const char *depends = pri->depends_on[0] ? pri->depends_on : sec->depends_on;
        const char *optdeps = pri->opt_deps[0] ? pri->opt_deps : sec->opt_deps;
        const char *provides = pri->provides[0] ? pri->provides : sec->provides;
        const char *conflicts = pri->conflicts[0] ? pri->conflicts : sec->conflicts;
        const char *inst_size = local_f.installed_size[0] ? local_f.installed_size : remote_f.installed_size;
        const char *packager = local_f.packager[0] ? local_f.packager : remote_f.packager;

        sbuf_t sb;
        sbuf_init(&sb, 4096);
        sbuf_append(&sb, "\"package\":{\"name\":");
        sbuf_append_json_str(&sb, pri->name[0] ? pri->name : name);
        sbuf_append(&sb, ",\"repo\":");
        sbuf_append_json_str(&sb, repo);
        sbuf_printf(&sb, ",\"installed\":%s,\"isAur\":%s",
                    local_f.found ? "true" : "false",
                    (is_aur || strcmp(repo, "aur") == 0) ? "true" : "false");
        sbuf_append(&sb, ",\"installedVersion\":");
        sbuf_append_json_str(&sb, local_f.version);
        sbuf_append(&sb, ",\"repoVersion\":");
        sbuf_append_json_str(&sb, remote_f.version);
        sbuf_append(&sb, ",\"description\":");
        sbuf_append_json_str(&sb, desc);
        sbuf_append(&sb, ",\"architecture\":");
        sbuf_append_json_str(&sb, pri->architecture[0] ? pri->architecture : sec->architecture);
        sbuf_append(&sb, ",\"url\":");
        sbuf_append_json_str(&sb, url);
        sbuf_append(&sb, ",\"aurUrl\":");
        sbuf_append_json_str(&sb, remote_f.aur_url);
        sbuf_append(&sb, ",\"licenses\":");
        sbuf_append_json_str(&sb, licenses);
        sbuf_append(&sb, ",\"groups\":");
        sbuf_append_json_str(&sb, pri->groups[0] ? pri->groups : sec->groups);
        sbuf_append(&sb, ",\"downloadSize\":");
        sbuf_append_json_str(&sb, remote_f.download_size);
        sbuf_append(&sb, ",\"installedSize\":");
        sbuf_append_json_str(&sb, inst_size);
        sbuf_append(&sb, ",\"packager\":");
        sbuf_append_json_str(&sb, packager);
        sbuf_append(&sb, ",\"maintainer\":");
        sbuf_append_json_str(&sb, remote_f.maintainer);
        sbuf_append(&sb, ",\"buildDate\":");
        sbuf_append_json_str(&sb, pri->build_date[0] ? pri->build_date : sec->build_date);
        sbuf_append(&sb, ",\"installDate\":");
        sbuf_append_json_str(&sb, local_f.install_date);
        sbuf_append(&sb, ",\"installReason\":");
        sbuf_append_json_str(&sb, local_f.install_reason);
        sbuf_append(&sb, ",\"votes\":");
        sbuf_append_json_str(&sb, remote_f.votes);
        sbuf_append(&sb, ",\"popularity\":");
        sbuf_append_json_str(&sb, remote_f.popularity);
        sbuf_append(&sb, ",\"outOfDate\":");
        sbuf_append_json_str(&sb, remote_f.out_of_date);
        sbuf_append(&sb, ",\"dependsOn\":");
        append_space_tokens_json_array(&sb, depends);
        sbuf_append(&sb, ",\"makeDeps\":");
        append_space_tokens_json_array(&sb, remote_f.make_deps);
        sbuf_append(&sb, ",\"requiredBy\":");
        append_space_tokens_json_array(&sb, local_f.required_by);
        sbuf_append(&sb, ",\"optionalFor\":");
        append_space_tokens_json_array(&sb, local_f.optional_for);
        sbuf_append(&sb, ",\"provides\":");
        append_space_tokens_json_array(&sb, provides);
        sbuf_append(&sb, ",\"conflicts\":");
        append_space_tokens_json_array(&sb, conflicts);
        sbuf_append(&sb, ",\"optionalDeps\":");
        sbuf_append_json_str(&sb, optdeps);

        if (include_files && local_f.found) {
            char *fbuf = malloc(131072);
            int total_files = 0, emitted_files = 0;
            sbuf_append(&sb, ",\"files\":[");
            if (fbuf) {
                char *fargv[] = { "pacman", "-Qlq", "--", name, NULL };
                if (exec_capture_pkg(fargv, fbuf, 131072, 6000, false) == 0) {
                    char *sp = NULL;
                    for (char *ln = strtok_r(fbuf, "\n", &sp); ln; ln = strtok_r(NULL, "\n", &sp)) {
                        if (!ln[0]) continue;
                        total_files++;
                        if (emitted_files < 300) {
                            if (emitted_files > 0) sbuf_append_char(&sb, ',');
                            sbuf_append_json_str(&sb, ln);
                            emitted_files++;
                        }
                    }
                }
                free(fbuf);
            }
            sbuf_printf(&sb, "],\"filesTotal\":%d", total_files);
        }

        sbuf_append_char(&sb, '}');
        bridge_client_send_ok(c, id, sb.data);
        sbuf_free(&sb);
        return true;
    }

    if (strcmp(cmd, "pkg_updates") == 0) {
        bool include_aur = true;
        bool refresh_db = false;
        json_get_bool(req_json, "includeAur", &include_aur);
        json_get_bool(req_json, "refreshDb", &refresh_db);

        bool yay_ok = has_binary("/usr/bin/yay");
        char *out_repo = calloc(1, 262144);
        char *out_aur = calloc(1, 262144);
        if (!out_repo || !out_aur) {
            free(out_repo);
            free(out_aur);
            bridge_client_send_err(c, id, "out of memory");
            return true;
        }

        if (refresh_db) {
            /* Safe non-root shadow DB refresh (like checkupdates) to avoid partial-upgrade hazards */
            char tmpdb[128], tmpsync[160], tmplocal[160];
            snprintf(tmpdb, sizeof(tmpdb), "/tmp/robot-pkg-checkdb-%u", (unsigned)getuid());
            snprintf(tmpsync, sizeof(tmpsync), "%s/sync", tmpdb);
            snprintf(tmplocal, sizeof(tmplocal), "%s/local", tmpdb);
            mkdir(tmpdb, 0700);
            mkdir(tmpsync, 0700);
            (void)symlink(PACMAN_LOCAL_DIR, tmplocal);

            char *sy_argv[] = {
                "pacman", "-Sy", "--dbpath", tmpdb, "--logfile", "/dev/null",
                "--color", "never", NULL
            };
            char dummy[4096];
            (void)exec_capture_pkg(sy_argv, dummy, sizeof(dummy), 30000, true);

            char *qu_argv[] = {
                "pacman", "-Qu", "--dbpath", tmpdb, "--color", "never", NULL
            };
            (void)exec_capture_pkg(qu_argv, out_repo, 262144, 10000, false);
        } else {
            char *qu_argv[] = { "pacman", "-Qu", "--color", "never", NULL };
            (void)exec_capture_pkg(qu_argv, out_repo, 262144, 10000, false);
        }

        if (include_aur && yay_ok) {
            char *qau_argv[] = { "yay", "-Qua", "--color", "never", NULL };
            (void)exec_capture_pkg(qau_argv, out_aur, 262144, 25000, false);
        }

        if (mgr) {
            pthread_mutex_lock(&mgr->cache_mu);
            refresh_repo_map_locked(mgr);
        }

        sbuf_t arr;
        sbuf_init(&arr, 4096);
        int count = 0;

        /* Parse official repo updates */
        char *sp = NULL;
        for (char *ln = strtok_r(out_repo, "\n", &sp); ln; ln = strtok_r(NULL, "\n", &sp)) {
            char pname[96] = {0}, oldv[64] = {0}, arrow[16] = {0}, newv[64] = {0};
            if (sscanf(ln, "%95s %63s %15s %63s", pname, oldv, arrow, newv) == 4 &&
                strcmp(arrow, "->") == 0) {
                const char *repo = mgr ? lookup_repo_locked(mgr, pname) : NULL;
                if (count > 0) sbuf_append_char(&arr, ',');
                sbuf_append(&arr, "{\"name\":");
                sbuf_append_json_str(&arr, pname);
                sbuf_append(&arr, ",\"oldVersion\":");
                sbuf_append_json_str(&arr, oldv);
                sbuf_append(&arr, ",\"newVersion\":");
                sbuf_append_json_str(&arr, newv);
                sbuf_append(&arr, ",\"repo\":");
                sbuf_append_json_str(&arr, repo ? repo : "repo");
                sbuf_append(&arr, ",\"isAur\":false}");
                count++;
            }
        }

        if (mgr) pthread_mutex_unlock(&mgr->cache_mu);

        /* Parse AUR updates */
        sp = NULL;
        for (char *ln = strtok_r(out_aur, "\n", &sp); ln; ln = strtok_r(NULL, "\n", &sp)) {
            char pname[96] = {0}, oldv[64] = {0}, arrow[16] = {0}, newv[64] = {0};
            if (sscanf(ln, "%95s %63s %15s %63s", pname, oldv, arrow, newv) == 4 &&
                strcmp(arrow, "->") == 0) {
                if (count > 0) sbuf_append_char(&arr, ',');
                sbuf_append(&arr, "{\"name\":");
                sbuf_append_json_str(&arr, pname);
                sbuf_append(&arr, ",\"oldVersion\":");
                sbuf_append_json_str(&arr, oldv);
                sbuf_append(&arr, ",\"newVersion\":");
                sbuf_append_json_str(&arr, newv);
                sbuf_append(&arr, ",\"repo\":\"aur\",\"isAur\":true}");
                count++;
            }
        }

        free(out_repo);
        free(out_aur);

        sbuf_t sb;
        sbuf_init(&sb, arr.len + 128);
        sbuf_printf(&sb, "\"total\":%d,\"yayAvailable\":%s,\"updates\":[",
                    count, yay_ok ? "true" : "false");
        sbuf_append_n(&sb, arr.data, arr.len);
        sbuf_append_char(&sb, ']');
        sbuf_free(&arr);
        bridge_client_send_ok(c, id, sb.data);
        sbuf_free(&sb);
        return true;
    }

    if (strcmp(cmd, "pkg_job_status") == 0) {
        int64_t since_seq = 0;
        json_get_int64(req_json, "sinceSeq", &since_seq);
        if (since_seq < 0) since_seq = 0;
        if (!mgr) {
            bridge_client_send_err(c, id, "package manager uninitialized");
            return true;
        }
        sbuf_t sb;
        sbuf_init(&sb, 4096);
        pthread_mutex_lock(&mgr->mu);
        append_job_summary_fields(&sb, mgr, (uint64_t)since_seq, true);
        pthread_mutex_unlock(&mgr->mu);
        bridge_client_send_ok(c, id, sb.data);
        sbuf_free(&sb);
        return true;
    }

    if (strcmp(cmd, "pkg_job_cancel") == 0) {
        if (!mgr) {
            bridge_client_send_err(c, id, "package manager uninitialized");
            return true;
        }
        pthread_mutex_lock(&mgr->mu);
        bool was_running = mgr->running;
        pid_t pgid = mgr->child_pgid;
        if (was_running) mgr->cancel_requested = true;
        pthread_mutex_unlock(&mgr->mu);
        if (was_running && pgid > 0) {
            kill(-pgid, SIGINT);
            kill(-pgid, SIGTERM);
        }
        bridge_client_send_ok(c, id, was_running ? "\"cancelling\":true" : "\"cancelling\":false");
        return true;
    }

    if (strcmp(cmd, "pkg_install") == 0) {
        const char *arr_v = json_obj_find_val(req_json, "packages");
        char **pkgs = NULL;
        int pkg_n = 0;
        if (arr_v && *arr_v == '[') {
            pkg_n = json_parse_string_array(arr_v, &pkgs, PKG_MAX_TARGETS);
        } else {
            char one[128] = {0};
            if (json_get_string(req_json, "name", one, sizeof(one)) && one[0]) {
                pkgs = calloc(1, sizeof(char *));
                if (pkgs) { pkgs[0] = strdup(one); pkg_n = 1; }
            }
        }
        if (pkg_n <= 0) {
            bridge_client_send_err(c, id, "missing packages");
            return true;
        }
        for (int i = 0; i < pkg_n; i++) {
            if (!validate_pkg_name(pkgs[i])) {
                for (int k = 0; k < pkg_n; k++) free(pkgs[k]);
                free(pkgs);
                bridge_client_send_err(c, id, "invalid package name");
                return true;
            }
        }

        char source[16] = "auto";
        bool reinstall = false;
        json_get_string(req_json, "source", source, sizeof(source));
        json_get_bool(req_json, "reinstall", &reinstall);

        bool use_yay = false;
        if (strcmp(source, "aur") == 0) {
            use_yay = true;
        } else if (strcmp(source, "auto") == 0) {
            if (!all_packages_in_sync_repos(mgr, pkgs, pkg_n)) {
                use_yay = true;
            }
        }

        if (use_yay && !has_binary("/usr/bin/yay")) {
            for (int k = 0; k < pkg_n; k++) free(pkgs[k]);
            free(pkgs);
            bridge_client_send_err(c, id, "yay_not_installed");
            return true;
        }

        int max_args = pkg_n + 20;
        char **argv = calloc((size_t)max_args, sizeof(char *));
        int argc = 0;
        if (use_yay) {
            argv[argc++] = strdup("yay");
            argv[argc++] = strdup("-S");
            argv[argc++] = strdup("--noconfirm");
            if (!reinstall) argv[argc++] = strdup("--needed");
            argv[argc++] = strdup("--answerclean");
            argv[argc++] = strdup("None");
            argv[argc++] = strdup("--answerdiff");
            argv[argc++] = strdup("None");
            argv[argc++] = strdup("--answeredit");
            argv[argc++] = strdup("None");
            argv[argc++] = strdup("--removemake");
            argv[argc++] = strdup("--color");
            argv[argc++] = strdup("never");
            argv[argc++] = strdup("--sudo=/usr/bin/sudo");
            argv[argc++] = strdup("--sudoflags=-n");
            argv[argc++] = strdup("--");
        } else {
            argv[argc++] = strdup("sudo");
            argv[argc++] = strdup("-n");
            argv[argc++] = strdup("pacman");
            argv[argc++] = strdup("-S");
            argv[argc++] = strdup("--noconfirm");
            if (!reinstall) argv[argc++] = strdup("--needed");
            argv[argc++] = strdup("--color");
            argv[argc++] = strdup("never");
            argv[argc++] = strdup("--");
        }
        for (int i = 0; i < pkg_n; i++) {
            argv[argc++] = pkgs[i]; /* transfer ownership */
        }
        argv[argc] = NULL;
        free(pkgs);

        char summary[256];
        snprintf(summary, sizeof(summary), "%s %s%s",
                 reinstall ? "Reinstall" : "Install",
                 argv[argc - pkg_n],
                 pkg_n > 1 ? " ..." : "");

        uint64_t jid = 0;
        char err_buf[128] = {0};
        if (!start_pkg_job(ctx, "install", summary, argv, argc, false, false, &jid,
                           err_buf, sizeof(err_buf))) {
            for (int i = 0; i < argc; i++) free(argv[i]);
            free(argv);
            bridge_client_send_err(c, id, err_buf);
            return true;
        }
        char extra[64];
        snprintf(extra, sizeof(extra), "\"jobId\":%llu", (unsigned long long)jid);
        bridge_client_send_ok(c, id, extra);
        return true;
    }

    if (strcmp(cmd, "pkg_remove") == 0) {
        const char *arr_v = json_obj_find_val(req_json, "packages");
        char **pkgs = NULL;
        int pkg_n = 0;
        if (arr_v && *arr_v == '[') {
            pkg_n = json_parse_string_array(arr_v, &pkgs, PKG_MAX_TARGETS);
        } else {
            char one[128] = {0};
            if (json_get_string(req_json, "name", one, sizeof(one)) && one[0]) {
                pkgs = calloc(1, sizeof(char *));
                if (pkgs) { pkgs[0] = strdup(one); pkg_n = 1; }
            }
        }
        if (pkg_n <= 0) {
            bridge_client_send_err(c, id, "missing packages");
            return true;
        }
        for (int i = 0; i < pkg_n; i++) {
            if (!validate_pkg_name(pkgs[i])) {
                for (int k = 0; k < pkg_n; k++) free(pkgs[k]);
                free(pkgs);
                bridge_client_send_err(c, id, "invalid package name");
                return true;
            }
        }

        bool purge = true;
        bool cascade = false;
        json_get_bool(req_json, "purge", &purge);
        json_get_bool(req_json, "cascade", &cascade);

        const char *rm_flag = "-R";
        if (cascade && purge) rm_flag = "-Rcns";
        else if (cascade) rm_flag = "-Rc";
        else if (purge) rm_flag = "-Rns";

        int max_args = pkg_n + 12;
        char **argv = calloc((size_t)max_args, sizeof(char *));
        int argc = 0;
        argv[argc++] = strdup("sudo");
        argv[argc++] = strdup("-n");
        argv[argc++] = strdup("pacman");
        argv[argc++] = strdup(rm_flag);
        argv[argc++] = strdup("--noconfirm");
        argv[argc++] = strdup("--color");
        argv[argc++] = strdup("never");
        argv[argc++] = strdup("--");
        for (int i = 0; i < pkg_n; i++) argv[argc++] = pkgs[i];
        argv[argc] = NULL;
        free(pkgs);

        char summary[256];
        snprintf(summary, sizeof(summary), "Remove %s%s",
                 argv[argc - pkg_n], pkg_n > 1 ? " ..." : "");

        uint64_t jid = 0;
        char err_buf[128] = {0};
        if (!start_pkg_job(ctx, "remove", summary, argv, argc, false, false, &jid,
                           err_buf, sizeof(err_buf))) {
            for (int i = 0; i < argc; i++) free(argv[i]);
            free(argv);
            bridge_client_send_err(c, id, err_buf);
            return true;
        }
        char extra[64];
        snprintf(extra, sizeof(extra), "\"jobId\":%llu", (unsigned long long)jid);
        bridge_client_send_ok(c, id, extra);
        return true;
    }

    if (strcmp(cmd, "pkg_upgrade") == 0) {
        bool include_aur = true;
        json_get_bool(req_json, "includeAur", &include_aur);
        bool use_yay = (include_aur && has_binary("/usr/bin/yay"));

        char **argv = calloc(20, sizeof(char *));
        int argc = 0;
        if (use_yay) {
            argv[argc++] = strdup("yay");
            argv[argc++] = strdup("-Syu");
            argv[argc++] = strdup("--noconfirm");
            argv[argc++] = strdup("--answerclean");
            argv[argc++] = strdup("None");
            argv[argc++] = strdup("--answerdiff");
            argv[argc++] = strdup("None");
            argv[argc++] = strdup("--answeredit");
            argv[argc++] = strdup("None");
            argv[argc++] = strdup("--color");
            argv[argc++] = strdup("never");
            argv[argc++] = strdup("--sudo=/usr/bin/sudo");
            argv[argc++] = strdup("--sudoflags=-n");
        } else {
            argv[argc++] = strdup("sudo");
            argv[argc++] = strdup("-n");
            argv[argc++] = strdup("pacman");
            argv[argc++] = strdup("-Syu");
            argv[argc++] = strdup("--noconfirm");
            argv[argc++] = strdup("--color");
            argv[argc++] = strdup("never");
        }
        argv[argc] = NULL;

        uint64_t jid = 0;
        char err_buf[128] = {0};
        if (!start_pkg_job(ctx, "upgrade", use_yay ? "System & AUR upgrade" : "System upgrade",
                           argv, argc, false, true, &jid, err_buf, sizeof(err_buf))) {
            for (int i = 0; i < argc; i++) free(argv[i]);
            free(argv);
            bridge_client_send_err(c, id, err_buf);
            return true;
        }
        char extra[64];
        snprintf(extra, sizeof(extra), "\"jobId\":%llu", (unsigned long long)jid);
        bridge_client_send_ok(c, id, extra);
        return true;
    }

    if (strcmp(cmd, "pkg_sync") == 0) {
        char **argv = calloc(10, sizeof(char *));
        int argc = 0;
        argv[argc++] = strdup("sudo");
        argv[argc++] = strdup("-n");
        argv[argc++] = strdup("pacman");
        argv[argc++] = strdup("-Sy");
        argv[argc++] = strdup("--noconfirm");
        argv[argc++] = strdup("--color");
        argv[argc++] = strdup("never");
        argv[argc] = NULL;

        uint64_t jid = 0;
        char err_buf[128] = {0};
        if (!start_pkg_job(ctx, "sync", "Sync package databases",
                           argv, argc, false, true, &jid, err_buf, sizeof(err_buf))) {
            for (int i = 0; i < argc; i++) free(argv[i]);
            free(argv);
            bridge_client_send_err(c, id, err_buf);
            return true;
        }
        char extra[64];
        snprintf(extra, sizeof(extra), "\"jobId\":%llu", (unsigned long long)jid);
        bridge_client_send_ok(c, id, extra);
        return true;
    }

    if (strcmp(cmd, "pkg_clean_cache") == 0) {
        bool all = false;
        json_get_bool(req_json, "all", &all);
        char **argv = calloc(10, sizeof(char *));
        int argc = 0;
        argv[argc++] = strdup("sudo");
        argv[argc++] = strdup("-n");
        argv[argc++] = strdup("pacman");
        argv[argc++] = strdup(all ? "-Scc" : "-Sc");
        argv[argc++] = strdup("--noconfirm");
        argv[argc++] = strdup("--color");
        argv[argc++] = strdup("never");
        argv[argc] = NULL;

        uint64_t jid = 0;
        char err_buf[128] = {0};
        if (!start_pkg_job(ctx, "clean", "Clean package cache",
                           argv, argc, true, false, &jid, err_buf, sizeof(err_buf))) {
            for (int i = 0; i < argc; i++) free(argv[i]);
            free(argv);
            bridge_client_send_err(c, id, err_buf);
            return true;
        }
        char extra[64];
        snprintf(extra, sizeof(extra), "\"jobId\":%llu", (unsigned long long)jid);
        bridge_client_send_ok(c, id, extra);
        return true;
    }

    if (strcmp(cmd, "pkg_remove_orphans") == 0) {
        str_set_t orphans;
        char *qdt_argv[] = { "pacman", "-Qdtq", NULL };
        collect_pacman_name_set(qdt_argv, &orphans);
        if (orphans.count == 0) {
            str_set_free(&orphans);
            bridge_client_send_err(c, id, "no orphan packages");
            return true;
        }
        size_t max_n = orphans.count > 256 ? 256 : orphans.count;
        char **argv = calloc(max_n + 12, sizeof(char *));
        int argc = 0;
        argv[argc++] = strdup("sudo");
        argv[argc++] = strdup("-n");
        argv[argc++] = strdup("pacman");
        argv[argc++] = strdup("-Rns");
        argv[argc++] = strdup("--noconfirm");
        argv[argc++] = strdup("--color");
        argv[argc++] = strdup("never");
        argv[argc++] = strdup("--");
        for (size_t i = 0; i < max_n; i++) {
            if (validate_pkg_name(orphans.items[i])) {
                argv[argc++] = strdup(orphans.items[i]);
            }
        }
        argv[argc] = NULL;
        str_set_free(&orphans);

        uint64_t jid = 0;
        char err_buf[128] = {0};
        if (!start_pkg_job(ctx, "orphans", "Remove orphan packages",
                           argv, argc, false, false, &jid, err_buf, sizeof(err_buf))) {
            for (int i = 0; i < argc; i++) free(argv[i]);
            free(argv);
            bridge_client_send_err(c, id, err_buf);
            return true;
        }
        char extra[64];
        snprintf(extra, sizeof(extra), "\"jobId\":%llu", (unsigned long long)jid);
        bridge_client_send_ok(c, id, extra);
        return true;
    }

    if (strcmp(cmd, "pkg_aur_setup") == 0) {
        if (!has_binary(AUR_SETUP_SCRIPT)) {
            bridge_client_send_err(c, id, "setup script missing");
            return true;
        }
        char mirror[256] = {0};
        json_get_string(req_json, "mirror", mirror, sizeof(mirror));
        if (mirror[0] && !validate_mirror_url(mirror)) {
            bridge_client_send_err(c, id, "invalid mirror url");
            return true;
        }

        char **argv = calloc(6, sizeof(char *));
        int argc = 0;
        argv[argc++] = strdup("sudo");
        argv[argc++] = strdup("-n");
        argv[argc++] = strdup(AUR_SETUP_SCRIPT);
        if (mirror[0]) argv[argc++] = strdup(mirror);
        argv[argc] = NULL;

        uint64_t jid = 0;
        char err_buf[128] = {0};
        if (!start_pkg_job(ctx, "aur_setup", "Set up archlinuxcn & yay",
                           argv, argc, false, true, &jid, err_buf, sizeof(err_buf))) {
            for (int i = 0; i < argc; i++) free(argv[i]);
            free(argv);
            bridge_client_send_err(c, id, err_buf);
            return true;
        }
        char extra[64];
        snprintf(extra, sizeof(extra), "\"jobId\":%llu", (unsigned long long)jid);
        bridge_client_send_ok(c, id, extra);
        return true;
    }

    if (strcmp(cmd, "pkg_clear_lock") == 0) {
        if (access(PACMAN_LOCK_FILE, F_OK) != 0) {
            bridge_client_send_ok(c, id, "\"removed\":false");
            return true;
        }
        if (mgr) {
            pthread_mutex_lock(&mgr->mu);
            bool busy = mgr->running;
            pthread_mutex_unlock(&mgr->mu);
            if (busy) {
                bridge_client_send_err(c, id, "package task is currently running");
                return true;
            }
        }
        char out[256];
        char *pg_argv[] = { "pgrep", "-x", "pacman", NULL };
        if (exec_capture_pkg(pg_argv, out, sizeof(out), 3000, false) == 0 && out[0]) {
            bridge_client_send_err(c, id, "pacman process is active");
            return true;
        }
        char *rm_argv[] = { "sudo", "-n", "rm", "-f", PACMAN_LOCK_FILE, NULL };
        if (exec_capture_pkg(rm_argv, out, sizeof(out), 5000, true) == 0) {
            bridge_client_send_ok(c, id, "\"removed\":true");
        } else {
            bridge_client_send_err(c, id, "failed to remove db.lck");
        }
        return true;
    }

    return false;
}
