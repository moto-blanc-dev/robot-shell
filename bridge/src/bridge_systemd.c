/*
 * bridge_systemd.c — Systemd Service Manager RPC backend for /run/robot-bridge/sys.sock
 *
 * Exposes native sd-bus (org.freedesktop.systemd1.Manager) unit listing, detailed unit/service
 * property inspection, lifecycle control (start/stop/restart/reload/enable/disable/mask/unmask/
 * reset_failed/daemon-reload), and journalctl logs for both system and user systemd scopes.
 *
 * Only reachable by privileged peers allowed on sys.sock (SO_PEERCRED uid 0 / 1000 / host uid).
 */

#include "bridge.h"

#include <ctype.h>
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

#define SYSTEMD_SVC      "org.freedesktop.systemd1"
#define SYSTEMD_PATH     "/org/freedesktop/systemd1"
#define SYSTEMD_MGR_IF   "org.freedesktop.systemd1.Manager"
#define SYSTEMD_UNIT_IF  "org.freedesktop.systemd1.Unit"
#define SYSTEMD_SERV_IF  "org.freedesktop.systemd1.Service"
#define DBUS_PROPS_IF    "org.freedesktop.DBus.Properties"

typedef struct svc_item {
    char name[160];
    char description[256];
    char load_state[32];
    char active_state[32];
    char sub_state[32];
    char unit_file_state[32];
    char fragment_path[256];
} svc_item_t;

typedef struct svc_detail_info {
    char id[160];
    char description[256];
    char load_state[32];
    char active_state[32];
    char sub_state[32];
    char unit_file_state[32];
    char fragment_path[256];
    char service_type[32];
    char user[64];
    char group[64];
    char result[48];
    uint64_t active_enter_us;
    uint64_t inactive_enter_us;
    uint64_t state_change_us;
    uint32_t main_pid;
    uint32_t exec_main_pid;
    int32_t exec_main_status;
    int32_t exec_main_code;
    uint32_t n_restarts;
    uint64_t memory_current;
    bool has_memory;
    uint64_t tasks_current;
    bool has_tasks;
    uint64_t cpu_usage_ns;
    bool has_cpu;
    bool can_start;
    bool can_stop;
    bool can_reload;
    bool need_daemon_reload;
    sbuf_t requires_json;
    sbuf_t wants_json;
    sbuf_t after_json;
} svc_detail_info_t;

/* =========================================================================
 * Validation & Subprocess Helpers
 * ========================================================================= */
static bool validate_unit_name(const char *unit) {
    if (!unit || !unit[0]) return false;
    size_t len = strlen(unit);
    if (len == 0 || len >= 255) return false;
    if (unit[0] == '-' || unit[0] == '.') return false;
    if (strstr(unit, "..") != NULL) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)unit[i];
        if (!(isalnum(c) || c == '@' || c == '.' || c == '_' || c == '-' || c == ':' || c == '\\')) {
            return false;
        }
    }
    return true;
}

static bool parse_scope_is_user(const char *req_json) {
    char scope[16] = {0};
    if (json_get_string(req_json, "scope", scope, sizeof(scope)) &&
        strcasecmp(scope, "user") == 0) {
        return true;
    }
    return false;
}

static bool contains_icase(const char *haystack, const char *needle) {
    if (!needle || !needle[0]) return true;
    if (!haystack || !haystack[0]) return false;
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return true;
    }
    return false;
}

static bool ends_with_str(const char *s, const char *suffix) {
    if (!s || !suffix) return false;
    size_t sl = strlen(s), sufl = strlen(suffix);
    return sl >= sufl && strcmp(s + sl - sufl, suffix) == 0;
}

static void read_unit_description_from_file(const char *path, char *out, size_t out_sz) {
    if (!path || !path[0] || !out || out_sz == 0) return;
    out[0] = '\0';
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[512];
    bool in_unit = false;
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '[') {
            in_unit = (strncmp(p, "[Unit]", 6) == 0);
            continue;
        }
        if (in_unit && strncmp(p, "Description=", 12) == 0) {
            char *v = p + 12;
            size_t len = strlen(v);
            while (len > 0 && (v[len - 1] == '\n' || v[len - 1] == '\r' || v[len - 1] == ' ')) {
                v[--len] = '\0';
            }
            snprintf(out, out_sz, "%s", v);
            break;
        }
    }
    fclose(f);
}

static int exec_capture_timeout(char *const argv[], char *out, size_t out_sz, int timeout_ms) {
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
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            close(devnull);
        }
        /* Clear O_NONBLOCK on child stdout/stderr */
        int fl = fcntl(pfd[1], F_GETFL, 0);
        if (fl >= 0) fcntl(pfd[1], F_SETFL, fl & ~O_NONBLOCK);
        dup2(pfd[1], STDOUT_FILENO);
        dup2(pfd[1], STDERR_FILENO);
        close(pfd[0]);
        close(pfd[1]);
        setenv("SYSTEMD_COLORS", "0", 1);
        setenv("NO_COLOR", "1", 1);
        setenv("LC_ALL", "C.UTF-8", 1);
        execvp(argv[0], argv);
        _exit(127);
    }

    close(pfd[1]);
    struct timespec start_ts;
    clock_gettime(CLOCK_MONOTONIC, &start_ts);
    size_t total = 0;
    bool timed_out = false;

    for (;;) {
        struct timespec now_ts;
        clock_gettime(CLOCK_MONOTONIC, &now_ts);
        int64_t elapsed_ms = (int64_t)(now_ts.tv_sec - start_ts.tv_sec) * 1000LL +
                             (int64_t)(now_ts.tv_nsec - start_ts.tv_nsec) / 1000000LL;
        int rem = timeout_ms - (int)elapsed_ms;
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
            char tmp[4096];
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

static sd_bus *acquire_scope_bus(bridge_ctx_t *ctx, bool is_user) {
    return is_user ? bridge_acquire_user_bus(ctx) : bridge_acquire_sys_bus(ctx);
}

static void release_scope_bus(bridge_ctx_t *ctx, bool is_user) {
    if (is_user) bridge_release_user_bus(ctx);
    else bridge_release_sys_bus(ctx);
}

/* =========================================================================
 * Unit List Collection via org.freedesktop.systemd1.Manager
 * ========================================================================= */
static int cmp_svc_item(const void *a, const void *b) {
    const svc_item_t *sa = (const svc_item_t *)a;
    const svc_item_t *sb = (const svc_item_t *)b;
    return strcasecmp(sa->name, sb->name);
}

static int find_svc_by_name(const svc_item_t *items, int count, const char *name) {
    for (int i = 0; i < count; i++) {
        if (strcmp(items[i].name, name) == 0) return i;
    }
    return -1;
}

static int collect_services_dbus(bridge_ctx_t *ctx, bool is_user, svc_item_t **out_items) {
    *out_items = NULL;
    sd_bus *bus = acquire_scope_bus(ctx, is_user);
    if (!bus) return -1;

    int cap = 256;
    int count = 0;
    svc_item_t *items = calloc((size_t)cap, sizeof(svc_item_t));
    if (!items) {
        release_scope_bus(ctx, is_user);
        return -1;
    }

    /* 1. Loaded units: ListUnitsByPatterns([], ["*.service"]) */
    {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_message *m = NULL, *reply = NULL;
        if (sd_bus_message_new_method_call(bus, &m, SYSTEMD_SVC, SYSTEMD_PATH,
                                           SYSTEMD_MGR_IF, "ListUnitsByPatterns") >= 0 &&
            sd_bus_message_open_container(m, 'a', "s") >= 0 &&
            sd_bus_message_close_container(m) >= 0 &&
            sd_bus_message_open_container(m, 'a', "s") >= 0 &&
            sd_bus_message_append(m, "s", "*.service") >= 0 &&
            sd_bus_message_close_container(m) >= 0 &&
            sd_bus_call(bus, m, 5000000ULL, &err, &reply) >= 0 && reply) {
            if (sd_bus_message_enter_container(reply, 'a', "(ssssssouso)") >= 0) {
                const char *name = NULL, *desc = NULL, *load = NULL;
                const char *active = NULL, *sub = NULL, *follow = NULL;
                const char *unit_path = NULL, *job_type = NULL, *job_path = NULL;
                uint32_t job_id = 0;
                while (sd_bus_message_read(reply, "(ssssssouso)",
                                           &name, &desc, &load, &active, &sub, &follow,
                                           &unit_path, &job_id, &job_type, &job_path) > 0) {
                    if (!name || !name[0]) continue;
                    /* Skip not-found phantom dependency references unless failed */
                    if (load && strcmp(load, "not-found") == 0 &&
                        (!active || strcmp(active, "failed") != 0)) {
                        continue;
                    }
                    if (count >= cap) {
                        int ncap = cap * 2;
                        svc_item_t *nitems = realloc(items, (size_t)ncap * sizeof(svc_item_t));
                        if (!nitems) break;
                        items = nitems;
                        cap = ncap;
                    }
                    svc_item_t *it = &items[count++];
                    memset(it, 0, sizeof(*it));
                    snprintf(it->name, sizeof(it->name), "%s", name);
                    snprintf(it->description, sizeof(it->description), "%s", desc ? desc : "");
                    snprintf(it->load_state, sizeof(it->load_state), "%s", load ? load : "");
                    snprintf(it->active_state, sizeof(it->active_state), "%s", active ? active : "");
                    snprintf(it->sub_state, sizeof(it->sub_state), "%s", sub ? sub : "");
                }
                sd_bus_message_exit_container(reply);
            }
        }
        sd_bus_message_unref(m);
        sd_bus_message_unref(reply);
        sd_bus_error_free(&err);
    }

    /* 2. Installed unit files: ListUnitFilesByPatterns([], ["*.service"]) */
    {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_message *m = NULL, *reply = NULL;
        if (sd_bus_message_new_method_call(bus, &m, SYSTEMD_SVC, SYSTEMD_PATH,
                                           SYSTEMD_MGR_IF, "ListUnitFilesByPatterns") >= 0 &&
            sd_bus_message_open_container(m, 'a', "s") >= 0 &&
            sd_bus_message_close_container(m) >= 0 &&
            sd_bus_message_open_container(m, 'a', "s") >= 0 &&
            sd_bus_message_append(m, "s", "*.service") >= 0 &&
            sd_bus_message_close_container(m) >= 0 &&
            sd_bus_call(bus, m, 5000000ULL, &err, &reply) >= 0 && reply) {
            if (sd_bus_message_enter_container(reply, 'a', "(ss)") >= 0) {
                const char *path = NULL, *state = NULL;
                while (sd_bus_message_read(reply, "(ss)", &path, &state) > 0) {
                    if (!path || !path[0]) continue;
                    const char *base = strrchr(path, '/');
                    base = base ? (base + 1) : path;
                    if (!base[0]) continue;
                    /* Skip uninstantiated template units (e.g. getty@.service) */
                    if (ends_with_str(base, "@.service")) continue;

                    int idx = find_svc_by_name(items, count, base);
                    if (idx >= 0) {
                        snprintf(items[idx].unit_file_state, sizeof(items[idx].unit_file_state),
                                 "%s", state ? state : "");
                        if (!items[idx].fragment_path[0]) {
                            snprintf(items[idx].fragment_path, sizeof(items[idx].fragment_path),
                                     "%s", path);
                        }
                        continue;
                    }

                    /* Skip pure aliases that are not loaded */
                    if (state && strcmp(state, "alias") == 0) continue;

                    if (count >= cap) {
                        int ncap = cap * 2;
                        svc_item_t *nitems = realloc(items, (size_t)ncap * sizeof(svc_item_t));
                        if (!nitems) break;
                        items = nitems;
                        cap = ncap;
                    }
                    svc_item_t *it = &items[count++];
                    memset(it, 0, sizeof(*it));
                    snprintf(it->name, sizeof(it->name), "%s", base);
                    snprintf(it->load_state, sizeof(it->load_state), "%s",
                             (state && strcmp(state, "masked") == 0) ? "masked" : "loaded");
                    snprintf(it->active_state, sizeof(it->active_state), "inactive");
                    snprintf(it->sub_state, sizeof(it->sub_state), "dead");
                    snprintf(it->unit_file_state, sizeof(it->unit_file_state), "%s",
                             state ? state : "");
                    snprintf(it->fragment_path, sizeof(it->fragment_path), "%s", path);
                    read_unit_description_from_file(path, it->description, sizeof(it->description));
                }
                sd_bus_message_exit_container(reply);
            }
        }
        sd_bus_message_unref(m);
        sd_bus_message_unref(reply);
        sd_bus_error_free(&err);
    }

    release_scope_bus(ctx, is_user);

    if (count > 1) {
        qsort(items, (size_t)count, sizeof(svc_item_t), cmp_svc_item);
    }
    *out_items = items;
    return count;
}

/* =========================================================================
 * Detailed Unit & Service Properties Inspection
 * ========================================================================= */
static void append_dbus_str_array_json(sd_bus_message *reply, sbuf_t *dst, int max_items) {
    if (sd_bus_message_enter_container(reply, 'a', "s") < 0) return;
    const char *s = NULL;
    int n = 0;
    while (sd_bus_message_read_basic(reply, 's', &s) > 0) {
        if (!s || !s[0]) continue;
        if (n < max_items) {
            if (dst->len > 0) sbuf_append_char(dst, ',');
            sbuf_append_json_str(dst, s);
            n++;
        }
    }
    sd_bus_message_exit_container(reply);
}

static void parse_unit_props_dict(sd_bus_message *reply, svc_detail_info_t *info, bool is_service_if) {
    if (sd_bus_message_enter_container(reply, 'a', "{sv}") < 0) return;
    while (sd_bus_message_enter_container(reply, 'e', "sv") > 0) {
        const char *key = NULL;
        if (sd_bus_message_read_basic(reply, 's', &key) <= 0 || !key) {
            sd_bus_message_skip(reply, "v");
            sd_bus_message_exit_container(reply);
            continue;
        }

        const char *contents = NULL;
        char type = 0;
        if (sd_bus_message_peek_type(reply, &type, &contents) <= 0 || type != 'v' || !contents) {
            sd_bus_message_skip(reply, "v");
            sd_bus_message_exit_container(reply);
            continue;
        }

        bool handled = false;
        if (!is_service_if) {
            if (strcmp(contents, "s") == 0 &&
                (strcmp(key, "Id") == 0 || strcmp(key, "Description") == 0 ||
                 strcmp(key, "LoadState") == 0 || strcmp(key, "ActiveState") == 0 ||
                 strcmp(key, "SubState") == 0 || strcmp(key, "UnitFileState") == 0 ||
                 strcmp(key, "FragmentPath") == 0)) {
                if (sd_bus_message_enter_container(reply, 'v', "s") >= 0) {
                    const char *v = NULL;
                    if (sd_bus_message_read_basic(reply, 's', &v) > 0 && v) {
                        if (strcmp(key, "Id") == 0) snprintf(info->id, sizeof(info->id), "%s", v);
                        else if (strcmp(key, "Description") == 0) snprintf(info->description, sizeof(info->description), "%s", v);
                        else if (strcmp(key, "LoadState") == 0) snprintf(info->load_state, sizeof(info->load_state), "%s", v);
                        else if (strcmp(key, "ActiveState") == 0) snprintf(info->active_state, sizeof(info->active_state), "%s", v);
                        else if (strcmp(key, "SubState") == 0) snprintf(info->sub_state, sizeof(info->sub_state), "%s", v);
                        else if (strcmp(key, "UnitFileState") == 0) snprintf(info->unit_file_state, sizeof(info->unit_file_state), "%s", v);
                        else if (strcmp(key, "FragmentPath") == 0) snprintf(info->fragment_path, sizeof(info->fragment_path), "%s", v);
                    }
                    sd_bus_message_exit_container(reply);
                    handled = true;
                }
            } else if (strcmp(contents, "t") == 0 &&
                       (strcmp(key, "ActiveEnterTimestamp") == 0 ||
                        strcmp(key, "InactiveEnterTimestamp") == 0 ||
                        strcmp(key, "StateChangeTimestamp") == 0)) {
                if (sd_bus_message_enter_container(reply, 'v', "t") >= 0) {
                    uint64_t v = 0;
                    if (sd_bus_message_read_basic(reply, 't', &v) > 0) {
                        if (strcmp(key, "ActiveEnterTimestamp") == 0) info->active_enter_us = v;
                        else if (strcmp(key, "InactiveEnterTimestamp") == 0) info->inactive_enter_us = v;
                        else if (strcmp(key, "StateChangeTimestamp") == 0) info->state_change_us = v;
                    }
                    sd_bus_message_exit_container(reply);
                    handled = true;
                }
            } else if (strcmp(contents, "b") == 0 &&
                       (strcmp(key, "CanStart") == 0 || strcmp(key, "CanStop") == 0 ||
                        strcmp(key, "CanReload") == 0 || strcmp(key, "NeedDaemonReload") == 0)) {
                if (sd_bus_message_enter_container(reply, 'v', "b") >= 0) {
                    int b = 0;
                    if (sd_bus_message_read_basic(reply, 'b', &b) > 0) {
                        if (strcmp(key, "CanStart") == 0) info->can_start = (b != 0);
                        else if (strcmp(key, "CanStop") == 0) info->can_stop = (b != 0);
                        else if (strcmp(key, "CanReload") == 0) info->can_reload = (b != 0);
                        else if (strcmp(key, "NeedDaemonReload") == 0) info->need_daemon_reload = (b != 0);
                    }
                    sd_bus_message_exit_container(reply);
                    handled = true;
                }
            } else if (strcmp(contents, "as") == 0 &&
                       (strcmp(key, "Requires") == 0 || strcmp(key, "Wants") == 0 ||
                        strcmp(key, "After") == 0)) {
                if (sd_bus_message_enter_container(reply, 'v', "as") >= 0) {
                    if (strcmp(key, "Requires") == 0) append_dbus_str_array_json(reply, &info->requires_json, 32);
                    else if (strcmp(key, "Wants") == 0) append_dbus_str_array_json(reply, &info->wants_json, 32);
                    else if (strcmp(key, "After") == 0) append_dbus_str_array_json(reply, &info->after_json, 32);
                    sd_bus_message_exit_container(reply);
                    handled = true;
                }
            }
        } else {
            if (strcmp(contents, "s") == 0 &&
                (strcmp(key, "Type") == 0 || strcmp(key, "User") == 0 ||
                 strcmp(key, "Group") == 0 || strcmp(key, "Result") == 0)) {
                if (sd_bus_message_enter_container(reply, 'v', "s") >= 0) {
                    const char *v = NULL;
                    if (sd_bus_message_read_basic(reply, 's', &v) > 0 && v) {
                        if (strcmp(key, "Type") == 0) snprintf(info->service_type, sizeof(info->service_type), "%s", v);
                        else if (strcmp(key, "User") == 0) snprintf(info->user, sizeof(info->user), "%s", v);
                        else if (strcmp(key, "Group") == 0) snprintf(info->group, sizeof(info->group), "%s", v);
                        else if (strcmp(key, "Result") == 0) snprintf(info->result, sizeof(info->result), "%s", v);
                    }
                    sd_bus_message_exit_container(reply);
                    handled = true;
                }
            } else if (strcmp(contents, "u") == 0 &&
                       (strcmp(key, "MainPID") == 0 || strcmp(key, "ExecMainPID") == 0 ||
                        strcmp(key, "NRestarts") == 0)) {
                if (sd_bus_message_enter_container(reply, 'v', "u") >= 0) {
                    uint32_t v = 0;
                    if (sd_bus_message_read_basic(reply, 'u', &v) > 0) {
                        if (strcmp(key, "MainPID") == 0) info->main_pid = v;
                        else if (strcmp(key, "ExecMainPID") == 0) info->exec_main_pid = v;
                        else if (strcmp(key, "NRestarts") == 0) info->n_restarts = v;
                    }
                    sd_bus_message_exit_container(reply);
                    handled = true;
                }
            } else if (strcmp(contents, "i") == 0 &&
                       (strcmp(key, "ExecMainStatus") == 0 || strcmp(key, "ExecMainCode") == 0)) {
                if (sd_bus_message_enter_container(reply, 'v', "i") >= 0) {
                    int32_t v = 0;
                    if (sd_bus_message_read_basic(reply, 'i', &v) > 0) {
                        if (strcmp(key, "ExecMainStatus") == 0) info->exec_main_status = v;
                        else if (strcmp(key, "ExecMainCode") == 0) info->exec_main_code = v;
                    }
                    sd_bus_message_exit_container(reply);
                    handled = true;
                }
            } else if (strcmp(contents, "t") == 0 &&
                       (strcmp(key, "MemoryCurrent") == 0 || strcmp(key, "TasksCurrent") == 0 ||
                        strcmp(key, "CPUUsageNSec") == 0)) {
                if (sd_bus_message_enter_container(reply, 'v', "t") >= 0) {
                    uint64_t v = 0;
                    if (sd_bus_message_read_basic(reply, 't', &v) > 0 && v != UINT64_MAX) {
                        if (strcmp(key, "MemoryCurrent") == 0) { info->memory_current = v; info->has_memory = true; }
                        else if (strcmp(key, "TasksCurrent") == 0) { info->tasks_current = v; info->has_tasks = true; }
                        else if (strcmp(key, "CPUUsageNSec") == 0) { info->cpu_usage_ns = v; info->has_cpu = true; }
                    }
                    sd_bus_message_exit_container(reply);
                    handled = true;
                }
            }
        }

        if (!handled) {
            sd_bus_message_skip(reply, "v");
        }
        sd_bus_message_exit_container(reply);
    }
    sd_bus_message_exit_container(reply);
}

static bool fetch_unit_detail_dbus(bridge_ctx_t *ctx, bool is_user, const char *unit,
                                   svc_detail_info_t *info) {
    memset(info, 0, sizeof(*info));
    sbuf_init(&info->requires_json, 64);
    sbuf_init(&info->wants_json, 64);
    sbuf_init(&info->after_json, 64);

    sd_bus *bus = acquire_scope_bus(ctx, is_user);
    if (!bus) return false;

    char obj_path[512] = {0};
    {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_message *reply = NULL;
        int r = sd_bus_call_method(bus, SYSTEMD_SVC, SYSTEMD_PATH, SYSTEMD_MGR_IF,
                                   "LoadUnit", &err, &reply, "s", unit);
        if (r >= 0 && reply) {
            const char *p = NULL;
            if (sd_bus_message_read(reply, "o", &p) > 0 && p) {
                snprintf(obj_path, sizeof(obj_path), "%s", p);
            }
        }
        sd_bus_message_unref(reply);
        sd_bus_error_free(&err);
    }

    if (!obj_path[0]) {
        release_scope_bus(ctx, is_user);
        return false;
    }

    /* Fetch org.freedesktop.systemd1.Unit properties */
    {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_message *reply = NULL;
        if (sd_bus_call_method(bus, SYSTEMD_SVC, obj_path, DBUS_PROPS_IF,
                               "GetAll", &err, &reply, "s", SYSTEMD_UNIT_IF) >= 0 && reply) {
            parse_unit_props_dict(reply, info, false);
        }
        sd_bus_message_unref(reply);
        sd_bus_error_free(&err);
    }

    /* Fetch org.freedesktop.systemd1.Service properties */
    if (ends_with_str(unit, ".service")) {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_message *reply = NULL;
        if (sd_bus_call_method(bus, SYSTEMD_SVC, obj_path, DBUS_PROPS_IF,
                               "GetAll", &err, &reply, "s", SYSTEMD_SERV_IF) >= 0 && reply) {
            parse_unit_props_dict(reply, info, true);
        }
        sd_bus_message_unref(reply);
        sd_bus_error_free(&err);
    }

    release_scope_bus(ctx, is_user);

    if (!info->id[0]) {
        snprintf(info->id, sizeof(info->id), "%s", unit);
    }
    return true;
}

static void free_svc_detail_info(svc_detail_info_t *info) {
    sbuf_free(&info->requires_json);
    sbuf_free(&info->wants_json);
    sbuf_free(&info->after_json);
}

static void append_detail_json(sbuf_t *sb, const svc_detail_info_t *info, bool is_user,
                               bool include_unit_file) {
    sbuf_append(sb, "{\"name\":");
    sbuf_append_json_str(sb, info->id);
    sbuf_append(sb, ",\"scope\":");
    sbuf_append_json_str(sb, is_user ? "user" : "system");
    sbuf_append(sb, ",\"description\":");
    sbuf_append_json_str(sb, info->description);
    sbuf_append(sb, ",\"loadState\":");
    sbuf_append_json_str(sb, info->load_state);
    sbuf_append(sb, ",\"activeState\":");
    sbuf_append_json_str(sb, info->active_state);
    sbuf_append(sb, ",\"subState\":");
    sbuf_append_json_str(sb, info->sub_state);
    sbuf_append(sb, ",\"unitFileState\":");
    sbuf_append_json_str(sb, info->unit_file_state);
    sbuf_append(sb, ",\"fragmentPath\":");
    sbuf_append_json_str(sb, info->fragment_path);
    sbuf_append(sb, ",\"serviceType\":");
    sbuf_append_json_str(sb, info->service_type);
    sbuf_append(sb, ",\"user\":");
    sbuf_append_json_str(sb, info->user);
    sbuf_append(sb, ",\"group\":");
    sbuf_append_json_str(sb, info->group);
    sbuf_append(sb, ",\"result\":");
    sbuf_append_json_str(sb, info->result);
    sbuf_printf(sb,
                ",\"activeEnterMs\":%llu,\"inactiveEnterMs\":%llu,\"stateChangeMs\":%llu"
                ",\"mainPid\":%u,\"execMainPid\":%u,\"execMainStatus\":%d,\"execMainCode\":%d"
                ",\"nRestarts\":%u,\"canStart\":%s,\"canStop\":%s,\"canReload\":%s"
                ",\"needDaemonReload\":%s",
                (unsigned long long)(info->active_enter_us / 1000ULL),
                (unsigned long long)(info->inactive_enter_us / 1000ULL),
                (unsigned long long)(info->state_change_us / 1000ULL),
                (unsigned)info->main_pid,
                (unsigned)info->exec_main_pid,
                (int)info->exec_main_status,
                (int)info->exec_main_code,
                (unsigned)info->n_restarts,
                info->can_start ? "true" : "false",
                info->can_stop ? "true" : "false",
                info->can_reload ? "true" : "false",
                info->need_daemon_reload ? "true" : "false");
    if (info->has_memory) {
        sbuf_printf(sb, ",\"memoryBytes\":%llu", (unsigned long long)info->memory_current);
    }
    if (info->has_tasks) {
        sbuf_printf(sb, ",\"tasksCurrent\":%llu", (unsigned long long)info->tasks_current);
    }
    if (info->has_cpu) {
        sbuf_printf(sb, ",\"cpuUsageMs\":%llu", (unsigned long long)(info->cpu_usage_ns / 1000000ULL));
    }
    sbuf_append(sb, ",\"requires\":[");
    if (info->requires_json.len > 0) sbuf_append_n(sb, info->requires_json.data, info->requires_json.len);
    sbuf_append(sb, "],\"wants\":[");
    if (info->wants_json.len > 0) sbuf_append_n(sb, info->wants_json.data, info->wants_json.len);
    sbuf_append(sb, "],\"after\":[");
    if (info->after_json.len > 0) sbuf_append_n(sb, info->after_json.data, info->after_json.len);
    sbuf_append_char(sb, ']');

    if (include_unit_file && info->fragment_path[0]) {
        char *buf = calloc(1, 32769);
        if (buf) {
            FILE *f = fopen(info->fragment_path, "r");
            if (f) {
                size_t n = fread(buf, 1, 32768, f);
                buf[n] = '\0';
                fclose(f);
            }
            sbuf_append(sb, ",\"unitFileContent\":");
            sbuf_append_json_str(sb, buf);
            free(buf);
        }
    }
    sbuf_append_char(sb, '}');
}

/* =========================================================================
 * Service Lifecycle Actions (sd-bus + sudo systemctl fallback)
 * ========================================================================= */
static bool run_systemctl_fallback(bool is_user, const char *subcmd, const char *unit,
                                   char *err_out, size_t err_sz) {
    char out[2048] = {0};
    int rc = -1;
    if (is_user) {
        if (unit) {
            char *argv[] = { "systemctl", "--user", (char *)subcmd, "--", (char *)unit, NULL };
            rc = exec_capture_timeout(argv, out, sizeof(out), 15000);
        } else {
            char *argv[] = { "systemctl", "--user", (char *)subcmd, NULL };
            rc = exec_capture_timeout(argv, out, sizeof(out), 15000);
        }
    } else {
        if (unit) {
            char *argv[] = { "sudo", "-n", "systemctl", (char *)subcmd, "--", (char *)unit, NULL };
            rc = exec_capture_timeout(argv, out, sizeof(out), 15000);
        } else {
            char *argv[] = { "sudo", "-n", "systemctl", (char *)subcmd, NULL };
            rc = exec_capture_timeout(argv, out, sizeof(out), 15000);
        }
    }
    if (rc == 0) return true;
    if (err_out && err_sz > 0) {
        size_t l = strlen(out);
        while (l > 0 && (out[l - 1] == '\n' || out[l - 1] == '\r')) out[--l] = '\0';
        snprintf(err_out, err_sz, "%s", out[0] ? out : "systemctl action failed");
    }
    return false;
}

static bool perform_unit_action(bridge_ctx_t *ctx, bool is_user, const char *unit,
                                const char *action, char *err_out, size_t err_sz) {
    if (err_out && err_sz > 0) err_out[0] = '\0';

    const char *fallback_cmd = NULL;
    bool need_reload_after = false;
    bool wait_settle = false;

    sd_bus *bus = acquire_scope_bus(ctx, is_user);
    bool dbus_ok = false;
    bool auth_denied = false;

    if (bus) {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_message *m = NULL, *reply = NULL;
        int r = -EINVAL;

        if (strcmp(action, "start") == 0) {
            fallback_cmd = "start";
            wait_settle = true;
            r = sd_bus_call_method(bus, SYSTEMD_SVC, SYSTEMD_PATH, SYSTEMD_MGR_IF,
                                   "StartUnit", &err, &reply, "ss", unit, "replace");
        } else if (strcmp(action, "stop") == 0) {
            fallback_cmd = "stop";
            wait_settle = true;
            r = sd_bus_call_method(bus, SYSTEMD_SVC, SYSTEMD_PATH, SYSTEMD_MGR_IF,
                                   "StopUnit", &err, &reply, "ss", unit, "replace");
        } else if (strcmp(action, "restart") == 0) {
            fallback_cmd = "restart";
            wait_settle = true;
            r = sd_bus_call_method(bus, SYSTEMD_SVC, SYSTEMD_PATH, SYSTEMD_MGR_IF,
                                   "RestartUnit", &err, &reply, "ss", unit, "replace");
        } else if (strcmp(action, "reload") == 0) {
            fallback_cmd = "reload";
            wait_settle = true;
            r = sd_bus_call_method(bus, SYSTEMD_SVC, SYSTEMD_PATH, SYSTEMD_MGR_IF,
                                   "ReloadOrRestartUnit", &err, &reply, "ss", unit, "replace");
        } else if (strcmp(action, "enable") == 0) {
            fallback_cmd = "enable";
            need_reload_after = true;
            if (sd_bus_message_new_method_call(bus, &m, SYSTEMD_SVC, SYSTEMD_PATH,
                                               SYSTEMD_MGR_IF, "EnableUnitFiles") >= 0 &&
                sd_bus_message_open_container(m, 'a', "s") >= 0 &&
                sd_bus_message_append(m, "s", unit) >= 0 &&
                sd_bus_message_close_container(m) >= 0 &&
                sd_bus_message_append(m, "bb", 0, 1) >= 0) {
                r = sd_bus_call(bus, m, 10000000ULL, &err, &reply);
            }
        } else if (strcmp(action, "disable") == 0) {
            fallback_cmd = "disable";
            need_reload_after = true;
            if (sd_bus_message_new_method_call(bus, &m, SYSTEMD_SVC, SYSTEMD_PATH,
                                               SYSTEMD_MGR_IF, "DisableUnitFiles") >= 0 &&
                sd_bus_message_open_container(m, 'a', "s") >= 0 &&
                sd_bus_message_append(m, "s", unit) >= 0 &&
                sd_bus_message_close_container(m) >= 0 &&
                sd_bus_message_append(m, "b", 0) >= 0) {
                r = sd_bus_call(bus, m, 10000000ULL, &err, &reply);
            }
        } else if (strcmp(action, "mask") == 0) {
            fallback_cmd = "mask";
            need_reload_after = true;
            if (sd_bus_message_new_method_call(bus, &m, SYSTEMD_SVC, SYSTEMD_PATH,
                                               SYSTEMD_MGR_IF, "MaskUnitFiles") >= 0 &&
                sd_bus_message_open_container(m, 'a', "s") >= 0 &&
                sd_bus_message_append(m, "s", unit) >= 0 &&
                sd_bus_message_close_container(m) >= 0 &&
                sd_bus_message_append(m, "bb", 0, 1) >= 0) {
                r = sd_bus_call(bus, m, 10000000ULL, &err, &reply);
            }
        } else if (strcmp(action, "unmask") == 0) {
            fallback_cmd = "unmask";
            need_reload_after = true;
            if (sd_bus_message_new_method_call(bus, &m, SYSTEMD_SVC, SYSTEMD_PATH,
                                               SYSTEMD_MGR_IF, "UnmaskUnitFiles") >= 0 &&
                sd_bus_message_open_container(m, 'a', "s") >= 0 &&
                sd_bus_message_append(m, "s", unit) >= 0 &&
                sd_bus_message_close_container(m) >= 0 &&
                sd_bus_message_append(m, "b", 0) >= 0) {
                r = sd_bus_call(bus, m, 10000000ULL, &err, &reply);
            }
        } else if (strcmp(action, "reset_failed") == 0) {
            fallback_cmd = "reset-failed";
            r = sd_bus_call_method(bus, SYSTEMD_SVC, SYSTEMD_PATH, SYSTEMD_MGR_IF,
                                   "ResetFailedUnit", &err, &reply, "s", unit);
        } else {
            snprintf(err_out, err_sz, "unsupported action");
            release_scope_bus(ctx, is_user);
            return false;
        }

        if (r >= 0) {
            dbus_ok = true;
            if (need_reload_after) {
                sd_bus_error rerr = SD_BUS_ERROR_NULL;
                sd_bus_message *rrep = NULL;
                (void)sd_bus_call_method(bus, SYSTEMD_SVC, SYSTEMD_PATH, SYSTEMD_MGR_IF,
                                         "Reload", &rerr, &rrep, "");
                sd_bus_message_unref(rrep);
                sd_bus_error_free(&rerr);
            }
        } else {
            if (err.name && (strstr(err.name, "AccessDenied") ||
                             strstr(err.name, "InteractiveAuthorizationRequired"))) {
                auth_denied = true;
            }
            if (err_out && err_sz > 0) {
                snprintf(err_out, err_sz, "%s",
                         (err.message && err.message[0]) ? err.message :
                         (err.name && err.name[0]) ? err.name : strerror(-r));
            }
        }

        sd_bus_message_unref(m);
        sd_bus_message_unref(reply);
        sd_bus_error_free(&err);
        release_scope_bus(ctx, is_user);
    }

    if (!dbus_ok && (auth_denied || !bus) && fallback_cmd) {
        if (!run_systemctl_fallback(is_user, fallback_cmd, unit, err_out, err_sz)) {
            return false;
        }
        dbus_ok = true;
    }

    if (!dbus_ok) return false;

    /* Give transient state transitions (activating/deactivating/reloading) a brief settle window */
    if (wait_settle) {
        for (int attempt = 0; attempt < 10; attempt++) {
            usleep(120000);
            svc_detail_info_t probe;
            if (fetch_unit_detail_dbus(ctx, is_user, unit, &probe)) {
                bool transitioning = (strcmp(probe.active_state, "activating") == 0 ||
                                      strcmp(probe.active_state, "deactivating") == 0 ||
                                      strcmp(probe.active_state, "reloading") == 0);
                free_svc_detail_info(&probe);
                if (!transitioning) break;
            } else {
                free_svc_detail_info(&probe);
                break;
            }
        }
    }

    return true;
}

/* =========================================================================
 * Command Dispatcher (svc_* on sys.sock)
 * ========================================================================= */
bool bridge_systemd_handle(bridge_ctx_t *ctx, bridge_client_t *c, int64_t id,
                           const char *cmd, const char *req_json) {
    if (strcmp(cmd, "svc_list") == 0) {
        bool is_user = parse_scope_is_user(req_json);
        char query[128] = {0};
        char state_filter[32] = "all";
        int offset = 0, limit = 300;
        json_get_string(req_json, "query", query, sizeof(query));
        json_get_string(req_json, "state", state_filter, sizeof(state_filter));
        json_get_int(req_json, "offset", &offset);
        json_get_int(req_json, "limit", &limit);
        if (offset < 0) offset = 0;
        if (limit <= 0 || limit > 1000) limit = 300;

        svc_item_t *all = NULL;
        int n = collect_services_dbus(ctx, is_user, &all);
        if (n < 0) {
            bridge_client_send_err(c, id, "systemd bus unavailable");
            return true;
        }

        int active_count = 0, failed_count = 0, matched_total = 0;
        sbuf_t arr;
        sbuf_init(&arr, 8192);
        int sent = 0;
        bool has_more = false;
        size_t max_bytes = BRIDGE_MAX_LINE - 4096;

        for (int i = 0; i < n; i++) {
            if (strcmp(all[i].active_state, "active") == 0) active_count++;
            if (strcmp(all[i].active_state, "failed") == 0) failed_count++;

            bool state_ok = true;
            if (strcmp(state_filter, "active") == 0 || strcmp(state_filter, "running") == 0) {
                state_ok = (strcmp(all[i].active_state, "active") == 0);
            } else if (strcmp(state_filter, "failed") == 0) {
                state_ok = (strcmp(all[i].active_state, "failed") == 0);
            } else if (strcmp(state_filter, "inactive") == 0) {
                state_ok = (strcmp(all[i].active_state, "inactive") == 0);
            } else if (strcmp(state_filter, "enabled") == 0) {
                state_ok = (strcmp(all[i].unit_file_state, "enabled") == 0 ||
                            strcmp(all[i].unit_file_state, "enabled-runtime") == 0);
            } else if (strcmp(state_filter, "disabled") == 0) {
                state_ok = (strcmp(all[i].unit_file_state, "disabled") == 0 ||
                            strcmp(all[i].unit_file_state, "masked") == 0);
            }
            if (!state_ok) continue;

            if (query[0] &&
                !contains_icase(all[i].name, query) &&
                !contains_icase(all[i].description, query)) {
                continue;
            }

            int cur_idx = matched_total++;
            if (cur_idx < offset) continue;
            if (sent >= limit) {
                has_more = true;
                continue;
            }

            sbuf_t entry;
            sbuf_init(&entry, 256);
            if (sent > 0) sbuf_append_char(&entry, ',');
            sbuf_append(&entry, "{\"name\":");
            sbuf_append_json_str(&entry, all[i].name);
            sbuf_append(&entry, ",\"description\":");
            sbuf_append_json_str(&entry, all[i].description);
            sbuf_append(&entry, ",\"loadState\":");
            sbuf_append_json_str(&entry, all[i].load_state);
            sbuf_append(&entry, ",\"activeState\":");
            sbuf_append_json_str(&entry, all[i].active_state);
            sbuf_append(&entry, ",\"subState\":");
            sbuf_append_json_str(&entry, all[i].sub_state);
            sbuf_append(&entry, ",\"unitFileState\":");
            sbuf_append_json_str(&entry, all[i].unit_file_state);
            sbuf_append_char(&entry, '}');

            if (sent > 0 && arr.len + entry.len + 256 > max_bytes) {
                sbuf_free(&entry);
                has_more = true;
                continue;
            }
            sbuf_append_n(&arr, entry.data, entry.len);
            sbuf_free(&entry);
            sent++;
        }
        free(all);

        sbuf_t sb;
        sbuf_init(&sb, arr.len + 192);
        sbuf_printf(&sb,
                    "\"scope\":\"%s\",\"total\":%d,\"allCount\":%d,\"activeCount\":%d,"
                    "\"failedCount\":%d,\"offset\":%d,\"hasMore\":%s,\"services\":[",
                    is_user ? "user" : "system", matched_total, n,
                    active_count, failed_count, offset, has_more ? "true" : "false");
        sbuf_append_n(&sb, arr.data, arr.len);
        sbuf_append_char(&sb, ']');
        sbuf_free(&arr);
        bridge_client_send_ok(c, id, sb.data);
        sbuf_free(&sb);
        return true;
    }

    if (strcmp(cmd, "svc_detail") == 0) {
        bool is_user = parse_scope_is_user(req_json);
        char unit[256] = {0};
        bool inc_file = false;
        json_get_string(req_json, "unit", unit, sizeof(unit));
        json_get_bool(req_json, "includeUnitFile", &inc_file);
        if (!validate_unit_name(unit)) {
            bridge_client_send_err(c, id, "invalid unit name");
            return true;
        }
        svc_detail_info_t info;
        if (!fetch_unit_detail_dbus(ctx, is_user, unit, &info)) {
            free_svc_detail_info(&info);
            bridge_client_send_err(c, id, "failed to query unit");
            return true;
        }
        sbuf_t sb;
        sbuf_init(&sb, inc_file ? 4096 : 1024);
        sbuf_append(&sb, "\"unit\":");
        append_detail_json(&sb, &info, is_user, inc_file);
        free_svc_detail_info(&info);
        bridge_client_send_ok(c, id, sb.data);
        sbuf_free(&sb);
        return true;
    }

    if (strcmp(cmd, "svc_action") == 0) {
        bool is_user = parse_scope_is_user(req_json);
        char unit[256] = {0};
        char action[32] = {0};
        json_get_string(req_json, "unit", unit, sizeof(unit));
        json_get_string(req_json, "action", action, sizeof(action));
        if (!validate_unit_name(unit)) {
            bridge_client_send_err(c, id, "invalid unit name");
            return true;
        }
        if (!action[0]) {
            bridge_client_send_err(c, id, "missing action");
            return true;
        }

        char err_buf[256] = {0};
        if (!perform_unit_action(ctx, is_user, unit, action, err_buf, sizeof(err_buf))) {
            bridge_client_send_err(c, id, err_buf[0] ? err_buf : "service action failed");
            return true;
        }

        svc_detail_info_t info;
        if (fetch_unit_detail_dbus(ctx, is_user, unit, &info)) {
            sbuf_t sb;
            sbuf_init(&sb, 1024);
            sbuf_append(&sb, "\"unit\":");
            append_detail_json(&sb, &info, is_user, false);
            free_svc_detail_info(&info);
            bridge_client_send_ok(c, id, sb.data);
            sbuf_free(&sb);
        } else {
            free_svc_detail_info(&info);
            bridge_client_send_ok(c, id, NULL);
        }
        return true;
    }

    if (strcmp(cmd, "svc_daemon_reload") == 0) {
        bool is_user = parse_scope_is_user(req_json);
        bool ok = false;
        char err_buf[256] = {0};

        sd_bus *bus = acquire_scope_bus(ctx, is_user);
        if (bus) {
            sd_bus_error err = SD_BUS_ERROR_NULL;
            sd_bus_message *reply = NULL;
            int r = sd_bus_call_method(bus, SYSTEMD_SVC, SYSTEMD_PATH, SYSTEMD_MGR_IF,
                                       "Reload", &err, &reply, "");
            if (r >= 0) ok = true;
            else if (err.message) snprintf(err_buf, sizeof(err_buf), "%s", err.message);
            sd_bus_message_unref(reply);
            sd_bus_error_free(&err);
            release_scope_bus(ctx, is_user);
        }
        if (!ok) {
            ok = run_systemctl_fallback(is_user, "daemon-reload", NULL, err_buf, sizeof(err_buf));
        }
        if (ok) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, err_buf[0] ? err_buf : "daemon-reload failed");
        return true;
    }

    if (strcmp(cmd, "svc_logs") == 0) {
        bool is_user = parse_scope_is_user(req_json);
        char unit[256] = {0};
        int lines = 100;
        json_get_string(req_json, "unit", unit, sizeof(unit));
        json_get_int(req_json, "lines", &lines);
        if (!validate_unit_name(unit)) {
            bridge_client_send_err(c, id, "invalid unit name");
            return true;
        }
        if (lines < 1) lines = 1;
        if (lines > 500) lines = 500;

        char lines_str[16];
        snprintf(lines_str, sizeof(lines_str), "%d", lines);
        size_t buf_sz = 196608;
        char *out = calloc(1, buf_sz);
        if (!out) {
            bridge_client_send_err(c, id, "out of memory");
            return true;
        }

        int rc = -1;
        if (is_user) {
            char *argv[] = {
                "journalctl", "--user", "--no-pager", "-o", "short-iso",
                "-n", lines_str, "-u", unit, NULL
            };
            rc = exec_capture_timeout(argv, out, buf_sz, 8000);
        } else {
            char *argv[] = {
                "journalctl", "--no-pager", "-o", "short-iso",
                "-n", lines_str, "-u", unit, NULL
            };
            rc = exec_capture_timeout(argv, out, buf_sz, 8000);
            if (rc != 0 || strstr(out, "not seeing messages from other users") != NULL ||
                strstr(out, "insufficient permissions") != NULL) {
                char *sargv[] = {
                    "sudo", "-n", "journalctl", "--no-pager", "-o", "short-iso",
                    "-n", lines_str, "-u", unit, NULL
                };
                int src = exec_capture_timeout(sargv, out, buf_sz, 8000);
                if (src == 0) rc = 0;
            }
        }

        if (rc < 0 && !out[0]) {
            free(out);
            bridge_client_send_err(c, id, "journalctl failed");
            return true;
        }

        sbuf_t sb;
        sbuf_init(&sb, strlen(out) + 128);
        sbuf_append(&sb, "\"unit\":");
        sbuf_append_json_str(&sb, unit);
        sbuf_append(&sb, ",\"scope\":");
        sbuf_append_json_str(&sb, is_user ? "user" : "system");
        sbuf_append(&sb, ",\"logs\":");
        sbuf_append_json_str(&sb, out);
        free(out);
        bridge_client_send_ok(c, id, sb.data);
        sbuf_free(&sb);
        return true;
    }

    return false;
}
