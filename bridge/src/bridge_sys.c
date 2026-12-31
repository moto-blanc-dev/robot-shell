#include "bridge.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysinfo.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define LOCALE1_SVC    "org.freedesktop.locale1"
#define LOCALE1_PATH   "/org/freedesktop/locale1"
#define LOCALE1_IF     "org.freedesktop.locale1"

#define TIMEDATE1_SVC  "org.freedesktop.timedate1"
#define TIMEDATE1_PATH "/org/freedesktop/timedate1"
#define TIMEDATE1_IF   "org.freedesktop.timedate1"

#define HOSTNAME1_SVC  "org.freedesktop.hostname1"
#define HOSTNAME1_PATH "/org/freedesktop/hostname1"
#define HOSTNAME1_IF   "org.freedesktop.hostname1"

#define BL_OUTER_DIR   "/sys/class/backlight/9ac0000.dsi.0"
#define BL_INNER_DIR   "/sys/class/backlight/9ac3000.dsi.0"
#define LED_WHITE      "/sys/class/leds/white:flash-1"
#define LED_AMBER      "/sys/class/leds/amber:flash-0"
#define FOLD_CONF      "/etc/blanc-fold.conf"

/* =========================================================================
 * Shared File & Subprocess Helpers
 * ========================================================================= */
bool bridge_read_file_str(const char *path, char *out, size_t out_sz) {
    if (!path || !out || out_sz == 0) return false;
    out[0] = '\0';
    FILE *f = fopen(path, "r");
    if (!f) return false;
    size_t n = fread(out, 1, out_sz - 1, f);
    fclose(f);
    out[n] = '\0';
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' ')) {
        out[--n] = '\0';
    }
    return true;
}

bool bridge_read_file_ll(const char *path, long long *val) {
    char buf[64];
    if (!val || !bridge_read_file_str(path, buf, sizeof(buf)) || !buf[0]) return false;
    char *end = NULL;
    long long v = strtoll(buf, &end, 10);
    if (end == buf) return false;
    *val = v;
    return true;
}

bool bridge_read_file_double(const char *path, double *val) {
    char buf[64];
    if (!val || !bridge_read_file_str(path, buf, sizeof(buf)) || !buf[0]) return false;
    char *end = NULL;
    double v = strtod(buf, &end);
    if (end == buf) return false;
    *val = v;
    return true;
}

bool bridge_write_sysfs_str(const char *path, const char *str) {
    if (!path || !str) return false;
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    size_t len = strlen(str);
    ssize_t w = write(fd, str, len);
    close(fd);
    return (w == (ssize_t)len);
}

bool bridge_write_file_trunc(const char *path, const char *str) {
    if (!path || !str) return false;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0664);
    if (fd < 0) {
        /* If file exists and dir isn't writable (e.g. /etc/blanc-fold.conf root:wheel 0664),
         * retry without O_CREAT so O_TRUNC still cleanly truncates existing bytes! */
        fd = open(path, O_WRONLY | O_TRUNC | O_CLOEXEC);
    }
    if (fd < 0) return false;
    size_t len = strlen(str);
    size_t off = 0;
    bool ok = true;
    while (off < len) {
        ssize_t w = write(fd, str + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        off += (size_t)w;
    }
    if (ok) (void)fsync(fd);
    close(fd);
    return ok;
}

bool bridge_exec_capture(char *const argv[], char *out, size_t out_sz) {
    if (!argv || !argv[0] || !out || out_sz == 0) return false;
    out[0] = '\0';
    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) < 0) return false;

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return false;
    }
    if (pid == 0) {
        dup2(pfd[1], STDOUT_FILENO);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        close(pfd[0]);
        close(pfd[1]);
        execvp(argv[0], argv);
        _exit(127);
    }

    close(pfd[1]);
    size_t total = 0;
    while (total + 1 < out_sz) {
        ssize_t n = read(pfd[0], out + total, out_sz - 1 - total);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        total += (size_t)n;
    }
    out[total] = '\0';
    close(pfd[0]);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

bool bridge_exec_quiet(char *const argv[]) {
    if (!argv || !argv[0]) return false;
    pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        execvp(argv[0], argv);
        _exit(127);
    }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

/* =========================================================================
 * System Locale (systemd-localed + ~/.config/environment.d)
 * ========================================================================= */
static void linux_locale_to_bcp47(const char *loc, char *out, size_t out_sz) {
    if (!loc || !loc[0]) {
        snprintf(out, out_sz, "en-US");
        return;
    }
    char base[64] = {0};
    size_t i = 0;
    while (loc[i] && loc[i] != '.' && loc[i] != '@' && i + 1 < sizeof(base)) {
        base[i] = (loc[i] == '_') ? '-' : loc[i];
        i++;
    }
    base[i] = '\0';
    if (strcmp(base, "C") == 0 || strcmp(base, "POSIX") == 0 || !base[0]) {
        snprintf(out, out_sz, "en-US");
        return;
    }
    snprintf(out, out_sz, "%s", base);
}

static bool bcp47_to_linux_locale(const char *tag, char *out, size_t out_sz) {
    if (!tag || !tag[0]) return false;
    static const struct { const char *tag; const char *loc; } kMap[] = {
        { "zh-CN",      "zh_CN.UTF-8" }, { "zh_CN",      "zh_CN.UTF-8" },
        { "zh-Hans",    "zh_CN.UTF-8" }, { "zh-Hans-CN", "zh_CN.UTF-8" },
        { "zh",         "zh_CN.UTF-8" }, { "zh-TW",      "zh_TW.UTF-8" },
        { "zh_TW",      "zh_TW.UTF-8" }, { "zh-Hant",    "zh_TW.UTF-8" },
        { "zh-HK",      "zh_HK.UTF-8" }, { "zh_HK",      "zh_HK.UTF-8" },
        { "en-US",      "en_US.UTF-8" }, { "en_US",      "en_US.UTF-8" },
        { "en",         "en_US.UTF-8" }, { "en-GB",      "en_GB.UTF-8" },
        { "en_GB",      "en_GB.UTF-8" }, { "en-AU",      "en_AU.UTF-8" },
        { "ja-JP",      "ja_JP.UTF-8" }, { "ja_JP",      "ja_JP.UTF-8" },
        { "ja",         "ja_JP.UTF-8" }, { "ko-KR",      "ko_KR.UTF-8" },
        { "ko_KR",      "ko_KR.UTF-8" }, { "ko",         "ko_KR.UTF-8" },
        { "de-DE",      "de_DE.UTF-8" }, { "de",         "de_DE.UTF-8" },
        { "fr-FR",      "fr_FR.UTF-8" }, { "fr",         "fr_FR.UTF-8" },
        { "es-ES",      "es_ES.UTF-8" }, { "es",         "es_ES.UTF-8" },
        { "it-IT",      "it_IT.UTF-8" }, { "it",         "it_IT.UTF-8" },
        { "pt-BR",      "pt_BR.UTF-8" }, { "pt",         "pt_PT.UTF-8" },
        { "ru-RU",      "ru_RU.UTF-8" }, { "ru",         "ru_RU.UTF-8" },
    };
    for (size_t i = 0; i < sizeof(kMap) / sizeof(kMap[0]); i++) {
        if (strcasecmp(tag, kMap[i].tag) == 0) {
            snprintf(out, out_sz, "%s", kMap[i].loc);
            return true;
        }
    }
    char clean[64] = {0};
    size_t len = strlen(tag);
    if (len >= sizeof(clean) - 8) return false;
    for (size_t i = 0; i < len; i++) {
        char c = tag[i];
        if (!(isalnum((unsigned char)c) || c == '_' || c == '-' || c == '.' || c == '@')) {
            return false;
        }
        clean[i] = (c == '-') ? '_' : c;
    }
    clean[len] = '\0';
    if (!strchr(clean, '.')) snprintf(out, out_sz, "%s.UTF-8", clean);
    else snprintf(out, out_sz, "%s", clean);
    return true;
}

static void read_locale_conf_fallback(char *lang_out, size_t lang_sz) {
    FILE *f = fopen("/etc/locale.conf", "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "LANG=", 5) == 0) {
            char *v = line + 5;
            size_t l = strlen(v);
            while (l > 0 && (v[l - 1] == '\n' || v[l - 1] == '\r' || v[l - 1] == '"' || v[l - 1] == '\'')) {
                v[--l] = '\0';
            }
            if (*v == '"' || *v == '\'') v++;
            if (*v) {
                size_t copy = strlen(v);
                if (copy >= lang_sz) copy = lang_sz - 1;
                memcpy(lang_out, v, copy);
                lang_out[copy] = '\0';
            }
            break;
        }
    }
    fclose(f);
}

char *bridge_sys_locale_json(bridge_ctx_t *ctx) {
    char lang[64] = {0};

    sd_bus *bus = bridge_acquire_sys_bus(ctx);
    if (bus) {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_message *reply = NULL;
        if (sd_bus_get_property(bus, LOCALE1_SVC, LOCALE1_PATH, LOCALE1_IF, "Locale",
                                &err, &reply, "as") >= 0 && reply) {
            if (sd_bus_message_enter_container(reply, 'a', "s") >= 0) {
                const char *entry = NULL;
                while (sd_bus_message_read_basic(reply, 's', &entry) > 0) {
                    if (entry && strncmp(entry, "LANG=", 5) == 0 && entry[5]) {
                        snprintf(lang, sizeof(lang), "%s", entry + 5);
                        break;
                    }
                }
                sd_bus_message_exit_container(reply);
            }
        }
        sd_bus_message_unref(reply);
        sd_bus_error_free(&err);
        bridge_release_sys_bus(ctx);
    }

    if (!lang[0]) read_locale_conf_fallback(lang, sizeof(lang));
    if (!lang[0]) {
        const char *env = getenv("LANG");
        if (env && env[0]) snprintf(lang, sizeof(lang), "%s", env);
        else snprintf(lang, sizeof(lang), "en_US.UTF-8");
    }

    char tag[64] = {0};
    linux_locale_to_bcp47(lang, tag, sizeof(tag));

    sbuf_t sb;
    sbuf_init(&sb, 1024);
    sbuf_append(&sb, "{\"lang\":");
    sbuf_append_json_str(&sb, lang);
    sbuf_append(&sb, ",\"languageTag\":");
    sbuf_append_json_str(&sb, tag);

    sbuf_append(&sb, ",\"generated\":[");
    char *loc_argv[] = { "locale", "-a", NULL };
    char loc_out[8192] = {0};
    if (bridge_exec_capture(loc_argv, loc_out, sizeof(loc_out))) {
        bool first = true;
        char *saveptr = NULL;
        for (char *tok = strtok_r(loc_out, "\r\n", &saveptr); tok; tok = strtok_r(NULL, "\r\n", &saveptr)) {
            if (!tok[0] || strcmp(tok, "C") == 0 || strcmp(tok, "POSIX") == 0 ||
                strcmp(tok, "C.utf8") == 0 || strcmp(tok, "C.UTF-8") == 0) {
                continue;
            }
            if (!first) sbuf_append_char(&sb, ',');
            first = false;
            sbuf_append_json_str(&sb, tok);
        }
    }
    sbuf_append(&sb, "],\"available\":[");

    FILE *lg = fopen("/etc/locale.gen", "r");
    int avail_count = 0;
    if (lg) {
        char seen[256][40];
        int seen_n = 0;
        char line[256];
        while (fgets(line, sizeof(line), lg)) {
            char *p = line;
            while (*p == '#' || *p == ' ' || *p == '\t') p++;
            char loc[64] = {0}, enc[32] = {0};
            if (sscanf(p, "%63s %31s", loc, enc) == 2 && strcasecmp(enc, "UTF-8") == 0 &&
                strstr(loc, "UTF-8") != NULL && !strchr(loc, '@')) {
                bool dup = false;
                for (int i = 0; i < seen_n; i++) {
                    if (strcmp(seen[i], loc) == 0) { dup = true; break; }
                }
                if (dup) continue;
                if (seen_n < 256) snprintf(seen[seen_n++], sizeof(seen[0]), "%.39s", loc);
                if (avail_count > 0) sbuf_append_char(&sb, ',');
                sbuf_append_json_str(&sb, loc);
                avail_count++;
            }
        }
        fclose(lg);
    }
    if (avail_count == 0) {
        sbuf_append(&sb, "\"en_US.UTF-8\",\"zh_CN.UTF-8\",\"zh_TW.UTF-8\",\"ja_JP.UTF-8\",\"ko_KR.UTF-8\"");
    }
    sbuf_append(&sb, "]}");
    return sbuf_detach(&sb);
}

static bool sys_locale_set(bridge_ctx_t *ctx, const char *locale_tag) {
    char linux_loc[64] = {0};
    if (!bcp47_to_linux_locale(locale_tag, linux_loc, sizeof(linux_loc))) return false;
    char lang_kv[96];
    snprintf(lang_kv, sizeof(lang_kv), "LANG=%s", linux_loc);

    bool dbus_ok = false;
    sd_bus *bus = bridge_acquire_sys_bus(ctx);
    if (bus) {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_message *m = NULL, *reply = NULL;
        if (sd_bus_message_new_method_call(bus, &m, LOCALE1_SVC, LOCALE1_PATH, LOCALE1_IF, "SetLocale") >= 0) {
            char *strv[] = { lang_kv, NULL };
            if (sd_bus_message_append_strv(m, strv) >= 0 && sd_bus_message_append(m, "b", 0) >= 0) {
                dbus_ok = (sd_bus_call(bus, m, 0, &err, &reply) >= 0);
            }
        }
        sd_bus_message_unref(m);
        sd_bus_message_unref(reply);
        sd_bus_error_free(&err);
        bridge_release_sys_bus(ctx);
    }

    const char *home = getenv("HOME");
    bool user_ok = false;
    if (home && home[0]) {
        char d1[320], d2[384], path[448], content[128];
        snprintf(d1, sizeof(d1), "%s/.config", home);
        snprintf(d2, sizeof(d2), "%s/environment.d", d1);
        snprintf(path, sizeof(path), "%s/90-robot-locale.conf", d2);
        mkdir(d1, 0755);
        mkdir(d2, 0755);
        snprintf(content, sizeof(content), "LANG=%s\n", linux_loc);
        user_ok = bridge_write_file_trunc(path, content);
    }

    setenv("LANG", linux_loc, 1);
    setlocale(LC_ALL, "");
    char *sc_argv[] = { "systemctl", "--user", "set-environment", lang_kv, NULL };
    bridge_exec_quiet(sc_argv);
    char *db_argv[] = { "dbus-update-activation-environment", "--systemd", "LANG", NULL };
    bridge_exec_quiet(db_argv);
    return dbus_ok || user_ok;
}

/* =========================================================================
 * System Date, Time & Timezone (systemd-timedated)
 * ========================================================================= */
char *bridge_sys_time_json(bridge_ctx_t *ctx) {
    char tz[128] = {0};
    int ntp = 0, ntp_sync = 0, can_ntp = 0;
    uint64_t time_usec = 0;

    sd_bus *bus = bridge_acquire_sys_bus(ctx);
    if (bus) {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        char *tz_s = NULL;
        if (sd_bus_get_property_string(bus, TIMEDATE1_SVC, TIMEDATE1_PATH, TIMEDATE1_IF,
                                       "Timezone", &err, &tz_s) >= 0 && tz_s) {
            snprintf(tz, sizeof(tz), "%s", tz_s);
            free(tz_s);
        }
        sd_bus_error_free(&err);
        sd_bus_get_property_trivial(bus, TIMEDATE1_SVC, TIMEDATE1_PATH, TIMEDATE1_IF, "NTP", &err, 'b', &ntp);
        sd_bus_error_free(&err);
        sd_bus_get_property_trivial(bus, TIMEDATE1_SVC, TIMEDATE1_PATH, TIMEDATE1_IF, "NTPSynchronized", &err, 'b', &ntp_sync);
        sd_bus_error_free(&err);
        sd_bus_get_property_trivial(bus, TIMEDATE1_SVC, TIMEDATE1_PATH, TIMEDATE1_IF, "CanNTP", &err, 'b', &can_ntp);
        sd_bus_error_free(&err);
        sd_bus_get_property_trivial(bus, TIMEDATE1_SVC, TIMEDATE1_PATH, TIMEDATE1_IF, "TimeUSec", &err, 't', &time_usec);
        sd_bus_error_free(&err);
        bridge_release_sys_bus(ctx);
    }

    if (!tz[0]) {
        char linkbuf[256] = {0};
        ssize_t n = readlink("/etc/localtime", linkbuf, sizeof(linkbuf) - 1);
        if (n > 0) {
            linkbuf[n] = '\0';
            const char *zi = strstr(linkbuf, "zoneinfo/");
            if (zi) snprintf(tz, sizeof(tz), "%s", zi + 9);
        }
        if (!tz[0]) snprintf(tz, sizeof(tz), "UTC");
    }

    int64_t epoch_ms = 0;
    if (time_usec > 0) {
        epoch_ms = (int64_t)(time_usec / 1000ULL);
    } else {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        epoch_ms = (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
    }

    time_t now_s = (time_t)(epoch_ms / 1000LL);
    struct tm lt;
    memset(&lt, 0, sizeof(lt));
    localtime_r(&now_s, &lt);

    sbuf_t sb;
    sbuf_init(&sb, 256);
    sbuf_append(&sb, "{\"timezone\":");
    sbuf_append_json_str(&sb, tz);
    sbuf_printf(&sb, ",\"ntp\":%s,\"ntpSynchronized\":%s,\"canNtp\":%s,\"epochMillis\":%lld,\"utcOffsetSec\":%ld}",
                ntp ? "true" : "false", ntp_sync ? "true" : "false",
                can_ntp ? "true" : "false", (long long)epoch_ms, lt.tm_gmtoff);
    return sbuf_detach(&sb);
}

static bool sys_time_set_tz(bridge_ctx_t *ctx, const char *tz) {
    if (!tz || !tz[0] || strstr(tz, "..")) return false;
    for (const char *p = tz; *p; p++) {
        if (!(isalnum((unsigned char)*p) || *p == '/' || *p == '_' || *p == '-' || *p == '+')) {
            return false;
        }
    }
    sd_bus *bus = bridge_acquire_sys_bus(ctx);
    if (!bus) return false;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    bool ok = (sd_bus_call_method(bus, TIMEDATE1_SVC, TIMEDATE1_PATH, TIMEDATE1_IF,
                                  "SetTimezone", &err, &reply, "sb", tz, 0) >= 0);
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    bridge_release_sys_bus(ctx);
    if (ok) {
        setenv("TZ", tz, 1);
        tzset();
    }
    return ok;
}

static bool sys_time_set_ntp(bridge_ctx_t *ctx, bool enabled) {
    sd_bus *bus = bridge_acquire_sys_bus(ctx);
    if (!bus) return false;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    bool ok = (sd_bus_call_method(bus, TIMEDATE1_SVC, TIMEDATE1_PATH, TIMEDATE1_IF,
                                  "SetNTP", &err, &reply, "bb", enabled ? 1 : 0, 0) >= 0);
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    bridge_release_sys_bus(ctx);
    return ok;
}

static bool sys_time_set_epoch_ms(bridge_ctx_t *ctx, int64_t epoch_ms) {
    if (epoch_ms <= 0) return false;
    sd_bus *bus = bridge_acquire_sys_bus(ctx);
    if (!bus) return false;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    int64_t usec = epoch_ms * 1000LL;
    bool ok = (sd_bus_call_method(bus, TIMEDATE1_SVC, TIMEDATE1_PATH, TIMEDATE1_IF,
                                  "SetTime", &err, &reply, "xbb", usec, 0, 0) >= 0);
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    bridge_release_sys_bus(ctx);
    return ok;
}

/* =========================================================================
 * System Hostname (systemd-hostnamed)
 * ========================================================================= */
char *bridge_sys_hostname_json(bridge_ctx_t *ctx) {
    char name[128] = {0};
    sd_bus *bus = bridge_acquire_sys_bus(ctx);
    if (bus) {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        char *pretty = NULL, *stat_h = NULL, *host = NULL;
        sd_bus_get_property_string(bus, HOSTNAME1_SVC, HOSTNAME1_PATH, HOSTNAME1_IF, "PrettyHostname", &err, &pretty);
        sd_bus_error_free(&err);
        if (pretty && pretty[0]) {
            snprintf(name, sizeof(name), "%s", pretty);
        } else {
            sd_bus_get_property_string(bus, HOSTNAME1_SVC, HOSTNAME1_PATH, HOSTNAME1_IF, "StaticHostname", &err, &stat_h);
            sd_bus_error_free(&err);
            if (stat_h && stat_h[0]) snprintf(name, sizeof(name), "%s", stat_h);
            else {
                sd_bus_get_property_string(bus, HOSTNAME1_SVC, HOSTNAME1_PATH, HOSTNAME1_IF, "Hostname", &err, &host);
                sd_bus_error_free(&err);
                if (host && host[0]) snprintf(name, sizeof(name), "%s", host);
            }
        }
        free(pretty);
        free(stat_h);
        free(host);
        bridge_release_sys_bus(ctx);
    }
    if (!name[0]) {
        if (gethostname(name, sizeof(name) - 1) != 0 || !name[0]) snprintf(name, sizeof(name), "blanc");
        name[sizeof(name) - 1] = '\0';
    }
    sbuf_t sb;
    sbuf_init(&sb, 160);
    sbuf_append(&sb, "{\"hostname\":");
    sbuf_append_json_str(&sb, name);
    sbuf_append_char(&sb, '}');
    return sbuf_detach(&sb);
}

static void make_hostname_slug(const char *pretty, char *slug, size_t slug_sz) {
    size_t j = 0;
    bool prev_dash = true;
    for (const unsigned char *p = (const unsigned char *)pretty; *p && j + 1 < slug_sz && j < 63; p++) {
        if (isalnum(*p)) {
            slug[j++] = (char)tolower(*p);
            prev_dash = false;
        } else if (!prev_dash) {
            slug[j++] = '-';
            prev_dash = true;
        }
    }
    while (j > 0 && slug[j - 1] == '-') j--;
    slug[j] = '\0';
    if (!slug[0]) snprintf(slug, slug_sz, "blanc");
}

static bool sys_hostname_set(bridge_ctx_t *ctx, const char *pretty_name) {
    if (!pretty_name || !pretty_name[0]) return false;
    sd_bus *bus = bridge_acquire_sys_bus(ctx);
    if (!bus) return false;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    bool ok_pretty = (sd_bus_call_method(bus, HOSTNAME1_SVC, HOSTNAME1_PATH, HOSTNAME1_IF,
                                         "SetPrettyHostname", &err, &reply, "sb", pretty_name, 0) >= 0);
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);

    char slug[64];
    make_hostname_slug(pretty_name, slug, sizeof(slug));
    reply = NULL;
    bool ok_static = (sd_bus_call_method(bus, HOSTNAME1_SVC, HOSTNAME1_PATH, HOSTNAME1_IF,
                                         "SetStaticHostname", &err, &reply, "sb", slug, 0) >= 0);
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    bridge_release_sys_bus(ctx);
    return ok_pretty || ok_static;
}

/* =========================================================================
 * Linux Dark Theme Sync (GTK3/GTK4/gsettings/theme.env)
 * ========================================================================= */
static bool sys_theme_get_dark(void) {
    const char *home = getenv("HOME");
    if (home && home[0]) {
        char path[448], buf[256];
        snprintf(path, sizeof(path), "%s/.config/robot-shell/theme.env", home);
        if (bridge_read_file_str(path, buf, sizeof(buf))) {
            if (strstr(buf, "ROBOT_THEME_DARK=1")) return true;
            if (strstr(buf, "ROBOT_THEME_DARK=0")) return false;
        }
        snprintf(path, sizeof(path), "%s/.config/gtk-3.0/settings.ini", home);
        FILE *f = fopen(path, "r");
        if (f) {
            char line[256];
            while (fgets(line, sizeof(line), f)) {
                if (strncmp(line, "gtk-application-prefer-dark-theme", 33) == 0) {
                    char *eq = strchr(line, '=');
                    if (eq) {
                        bool dark = (strstr(eq + 1, "1") != NULL || strcasestr(eq + 1, "true") != NULL);
                        fclose(f);
                        return dark;
                    }
                }
            }
            fclose(f);
        }
    }
    char *gs_argv[] = { "gsettings", "get", "org.gnome.desktop.interface", "color-scheme", NULL };
    char out[128] = {0};
    if (bridge_exec_capture(gs_argv, out, sizeof(out))) {
        return (strstr(out, "prefer-dark") != NULL);
    }
    return false;
}

static bool write_gtk_dark_ini(const char *dir, bool dark) {
    char path[448];
    snprintf(path, sizeof(path), "%s/settings.ini", dir);
    sbuf_t out;
    sbuf_init(&out, 512);
    bool wrote_key = false, has_section = false;

    FILE *f = fopen(path, "r");
    if (f) {
        char line[512];
        while (fgets(line, sizeof(line), f)) {
            if (strncmp(line, "[Settings]", 10) == 0) has_section = true;
            if (strncmp(line, "gtk-application-prefer-dark-theme", 33) == 0) {
                sbuf_printf(&out, "gtk-application-prefer-dark-theme=%d\n", dark ? 1 : 0);
                wrote_key = true;
            } else {
                sbuf_append(&out, line);
            }
        }
        fclose(f);
    }
    if (!has_section) {
        sbuf_t prefixed;
        sbuf_init(&prefixed, out.len + 128);
        sbuf_append(&prefixed, "[Settings]\n");
        sbuf_printf(&prefixed, "gtk-application-prefer-dark-theme=%d\n", dark ? 1 : 0);
        if (out.len > 0) sbuf_append_n(&prefixed, out.data, out.len);
        sbuf_free(&out);
        out = prefixed;
    } else if (!wrote_key) {
        if (out.len > 0 && out.data[out.len - 1] != '\n') sbuf_append_char(&out, '\n');
        sbuf_printf(&out, "gtk-application-prefer-dark-theme=%d\n", dark ? 1 : 0);
    }

    bool ok = bridge_write_file_trunc(path, out.data);
    sbuf_free(&out);
    return ok;
}

static bool sys_theme_set_dark(bool dark) {
    const char *home = getenv("HOME");
    if (!home || !home[0]) return false;
    char cfg[320], gtk3[384], gtk4[384], rdir[384], tenv[448], env_txt[64];
    snprintf(cfg, sizeof(cfg), "%s/.config", home);
    snprintf(gtk3, sizeof(gtk3), "%s/gtk-3.0", cfg);
    snprintf(gtk4, sizeof(gtk4), "%s/gtk-4.0", cfg);
    snprintf(rdir, sizeof(rdir), "%s/robot-shell", cfg);
    snprintf(tenv, sizeof(tenv), "%s/theme.env", rdir);
    mkdir(cfg, 0755);
    mkdir(gtk3, 0755);
    mkdir(gtk4, 0755);
    mkdir(rdir, 0755);

    bool ok3 = write_gtk_dark_ini(gtk3, dark);
    bool ok4 = write_gtk_dark_ini(gtk4, dark);
    snprintf(env_txt, sizeof(env_txt), "ROBOT_THEME_DARK=%d\n", dark ? 1 : 0);
    bridge_write_file_trunc(tenv, env_txt);

    char *gs_argv[] = {
        "gsettings", "set", "org.gnome.desktop.interface", "color-scheme",
        dark ? "prefer-dark" : "default", NULL
    };
    bridge_exec_quiet(gs_argv);
    return ok3 || ok4;
}

/* =========================================================================
 * Dual-DSI Backlight & Dual-LED Flashlight
 * ========================================================================= */
static int resolve_active_display(bridge_ctx_t *ctx, const char **resolved_name) {
    bridge_fold_state_t st;
    bridge_fold_get_snapshot(ctx, &st);
    bool outer_active = false;
    if (strcmp(st.display_control, "android") == 0) {
        bool in_on = (strcmp(st.inner_power, "off") != 0);
        bool out_on = (strcmp(st.outer_power, "off") != 0);
        if (out_on && !in_on) outer_active = true;
        else if (in_on && !out_on) outer_active = false;
        else outer_active = st.folded;
    } else {
        outer_active = st.folded || (strcmp(st.active_output, "DSI-1") == 0);
    }
    if (outer_active) {
        if (resolved_name) *resolved_name = "outer";
        return BRIDGE_DISPLAY_OUTER;
    }
    if (resolved_name) *resolved_name = "inner";
    return BRIDGE_DISPLAY_INNER;
}

/* Parse "display" field accepting JSON integer 0|1 OR strings "0"|"1"|"inner"|"outer"|"DSI-2"|"DSI-1"|"active"|"all".
 * Returns BRIDGE_DISPLAY_INNER (0), BRIDGE_DISPLAY_OUTER (1), BRIDGE_DISPLAY_ALL (2), or -1 on invalid selector. */
static int parse_display_target_json(bridge_ctx_t *ctx, const char *req_json,
                                     bool allow_active_default, bool allow_all,
                                     const char **resolved_name) {
    char disp_s[32] = {0};
    int disp_i = -1;

    if (json_get_string(req_json, "display", disp_s, sizeof(disp_s))) {
        if (!disp_s[0] || strcasecmp(disp_s, "active") == 0) {
            if (!allow_active_default) return -1;
            return resolve_active_display(ctx, resolved_name);
        }
        if (strcmp(disp_s, "0") == 0 || strcasecmp(disp_s, "inner") == 0 ||
            strcasecmp(disp_s, "DSI-2") == 0 || strcasecmp(disp_s, "primary") == 0) {
            if (resolved_name) *resolved_name = "inner";
            return BRIDGE_DISPLAY_INNER;
        }
        if (strcmp(disp_s, "1") == 0 || strcasecmp(disp_s, "outer") == 0 ||
            strcasecmp(disp_s, "DSI-1") == 0 || strcasecmp(disp_s, "secondary") == 0) {
            if (resolved_name) *resolved_name = "outer";
            return BRIDGE_DISPLAY_OUTER;
        }
        if (strcasecmp(disp_s, "all") == 0) {
            if (!allow_all) return -1;
            if (resolved_name) *resolved_name = "all";
            return BRIDGE_DISPLAY_ALL;
        }
        return -1;
    }

    if (json_get_int(req_json, "display", &disp_i)) {
        if (disp_i == 0) {
            if (resolved_name) *resolved_name = "inner";
            return BRIDGE_DISPLAY_INNER;
        }
        if (disp_i == 1) {
            if (resolved_name) *resolved_name = "outer";
            return BRIDGE_DISPLAY_OUTER;
        }
        return -1;
    }

    if (!allow_active_default) return -1;
    return resolve_active_display(ctx, resolved_name);
}

static bool resolve_backlight_dir(int display_id, char *out, size_t out_sz) {
    bool has_outer = (access(BL_OUTER_DIR "/brightness", F_OK) == 0);
    bool has_inner = (access(BL_INNER_DIR "/brightness", F_OK) == 0);
    if (has_outer || has_inner) {
        /* On blanc (dual-DSI), strictly target the requested panel with zero cross-panel fallback */
        const char *target = (display_id == BRIDGE_DISPLAY_OUTER) ? BL_OUTER_DIR : BL_INNER_DIR;
        if ((display_id == BRIDGE_DISPLAY_OUTER && has_outer) ||
            (display_id == BRIDGE_DISPLAY_INNER && has_inner)) {
            snprintf(out, out_sz, "%s", target);
            return true;
        }
        return false;
    }
    DIR *d = opendir("/sys/class/backlight");
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (de->d_name[0] == '.') continue;
            snprintf(out, out_sz, "/sys/class/backlight/%.200s", de->d_name);
            closedir(d);
            return true;
        }
        closedir(d);
    }
    return false;
}

static bool set_one_backlight_raw(const char *dir, long long raw) {
    char max_p[320], cur_p[320], val_s[32];
    snprintf(max_p, sizeof(max_p), "%s/max_brightness", dir);
    snprintf(cur_p, sizeof(cur_p), "%s/brightness", dir);
    long long max_v = 0;
    if (!bridge_read_file_ll(max_p, &max_v) || max_v <= 0) return false;
    if (raw < 0) raw = 0;
    if (raw > max_v) raw = max_v;
    snprintf(val_s, sizeof(val_s), "%lld\n", raw);
    return bridge_write_sysfs_str(cur_p, val_s);
}

static bool set_one_backlight_norm(const char *dir, double norm) {
    char max_p[320];
    snprintf(max_p, sizeof(max_p), "%s/max_brightness", dir);
    long long max_v = 0;
    if (!bridge_read_file_ll(max_p, &max_v) || max_v <= 0) return false;
    if (norm < 0.0) norm = 0.0;
    if (norm > 1.0) norm = 1.0;
    return set_one_backlight_raw(dir, (long long)llround(norm * (double)max_v));
}

bool bridge_sys_flashlight_get(void) {
    long long w = 0, a = 0;
    bridge_read_file_ll(LED_WHITE "/brightness", &w);
    bridge_read_file_ll(LED_AMBER "/brightness", &a);
    return (w > 0 || a > 0);
}

bool bridge_sys_flashlight_set(bool enabled, float intensity) {
    if (intensity < 0.0f) intensity = 0.0f;
    if (intensity > 1.0f) intensity = 1.0f;
    if (enabled && intensity == 0.0f) intensity = 0.8f;

    long long wmax = 255, amax = 255;
    bridge_read_file_ll(LED_WHITE "/max_brightness", &wmax);
    bridge_read_file_ll(LED_AMBER "/max_brightness", &amax);
    if (wmax <= 0) wmax = 255;
    if (amax <= 0) amax = 255;

    char wbuf[32], abuf[32];
    snprintf(wbuf, sizeof(wbuf), "%lld\n", enabled ? (long long)llround(intensity * (double)wmax) : 0LL);
    snprintf(abuf, sizeof(abuf), "%lld\n", enabled ? (long long)llround(intensity * 0.5 * (double)amax) : 0LL);
    bool ok1 = bridge_write_sysfs_str(LED_WHITE "/brightness", wbuf);
    bool ok2 = bridge_write_sysfs_str(LED_AMBER "/brightness", abuf);
    return ok1 || ok2;
}

static bool logind_power_call(bridge_ctx_t *ctx, const char *method) {
    sd_bus *bus = bridge_acquire_sys_bus(ctx);
    if (!bus) return false;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    bool ok = (sd_bus_call_method(bus, "org.freedesktop.login1", "/org/freedesktop/login1",
                                  "org.freedesktop.login1.Manager", method,
                                  &err, &reply, "b", 0) >= 0);
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    bridge_release_sys_bus(ctx);
    return ok;
}

/* =========================================================================
 * Fold Policy (/etc/blanc-fold.conf, atomic O_TRUNC + SIGHUP to robot-wm)
 * ========================================================================= */
static void read_fold_config_fields(sbuf_t *sb) {
    char action[32] = "continue";
    bool unfold_wake = true;
    int debounce_ms = 150;
    char sensor_mode[32] = "any";

    FILE *f = fopen(FOLD_CONF, "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            char *p = line;
            while (*p && isspace((unsigned char)*p)) p++;
            if (*p == '#' || *p == '\0') continue;
            char *eq = strchr(p, '=');
            if (!eq) continue;
            *eq = '\0';
            char *val = eq + 1;
            size_t vl = strlen(val);
            while (vl > 0 && isspace((unsigned char)val[vl - 1])) val[--vl] = '\0';

            if (strcmp(p, "FOLD_ACTION") == 0) snprintf(action, sizeof(action), "%s", val);
            else if (strcmp(p, "UNFOLD_WAKE") == 0) unfold_wake = (atoi(val) != 0);
            else if (strcmp(p, "DEBOUNCE_MS") == 0) debounce_ms = atoi(val);
            else if (strcmp(p, "FOLD_SENSOR_MODE") == 0) snprintf(sensor_mode, sizeof(sensor_mode), "%s", val);
        }
        fclose(f);
    }

    sbuf_append(sb, "\"foldAction\":");
    sbuf_append_json_str(sb, action);
    sbuf_printf(sb, ",\"unfoldWake\":%s,\"debounceMs\":%d,\"foldSensorMode\":",
                unfold_wake ? "true" : "false", debounce_ms);
    sbuf_append_json_str(sb, sensor_mode);
}

static bool write_fold_config(const char *req_json) {
    char action[32] = "continue";
    bool unfold_wake = true;
    int debounce_ms = 150;
    char sensor_mode[32] = "any";

    json_get_string(req_json, "foldAction", action, sizeof(action));
    json_get_bool(req_json, "unfoldWake", &unfold_wake);
    json_get_int(req_json, "debounceMs", &debounce_ms);
    json_get_string(req_json, "foldSensorMode", sensor_mode, sizeof(sensor_mode));

    /* Whitelist values cleanly */
    if (strcmp(action, "continue") != 0 && strcmp(action, "sleep") != 0 &&
        strcmp(action, "stay_inner") != 0 && strcmp(action, "outer_only") != 0) {
        snprintf(action, sizeof(action), "continue");
    }
    if (strcmp(sensor_mode, "any") != 0 && strcmp(sensor_mode, "both") != 0 &&
        strcmp(sensor_mode, "lid") != 0 && strcmp(sensor_mode, "cover") != 0) {
        snprintf(sensor_mode, sizeof(sensor_mode), "any");
    }
    if (debounce_ms < 0) debounce_ms = 0;
    if (debounce_ms > 2000) debounce_ms = 2000;

    char content[512];
    snprintf(content, sizeof(content),
             "# Motorola Razr Fold (blanc) screen switching policy\n"
             "FOLD_ACTION=%s\n"
             "UNFOLD_WAKE=%d\n"
             "DEBOUNCE_MS=%d\n"
             "FOLD_SENSOR_MODE=%s\n",
             action, unfold_wake ? 1 : 0, debounce_ms, sensor_mode);

    bool ok = bridge_write_file_trunc(FOLD_CONF, content);
    if (ok) {
        /* Notify robot-wm to reload /etc/blanc-fold.conf */
        char *hup_argv[] = { "pkill", "-HUP", "-x", "robot-wm", NULL };
        bridge_exec_quiet(hup_argv);
    }
    return ok;
}

/* =========================================================================
 * robot-linux-compositor Environment & Status
 * ========================================================================= */
typedef struct linux_comp_env {
    char wayland_display[128];
    char x11_display[64];
    char socket_path[256];
    bool env_loaded;
} linux_comp_env_t;

static void get_linux_compositor_env_path(char *out, size_t out_sz) {
    const char *explicit_p = getenv("ROBOT_LINUX_ENV_FILE");
    if (explicit_p && explicit_p[0]) {
        snprintf(out, out_sz, "%s", explicit_p);
        return;
    }
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    if (xdg && xdg[0]) {
        snprintf(out, out_sz, "%s/robot-linux-compositor.env", xdg);
        return;
    }
    snprintf(out, out_sz, "/run/user/%u/robot-linux-compositor.env", (unsigned)getuid());
}

static bool read_linux_compositor_env(const bridge_ctx_t *ctx, linux_comp_env_t *out) {
    memset(out, 0, sizeof(*out));
    const char *env_sock = getenv("ROBOT_LINUX_WM_SOCKET");
    if (env_sock && env_sock[0]) {
        snprintf(out->socket_path, sizeof(out->socket_path), "%s", env_sock);
    } else if (ctx && ctx->socket_dir[0]) {
        int n = snprintf(out->socket_path, sizeof(out->socket_path), "%s/linux-wm.sock", ctx->socket_dir);
        if (n < 0 || (size_t)n >= sizeof(out->socket_path)) {
            snprintf(out->socket_path, sizeof(out->socket_path), "/run/robot-bridge/linux-wm.sock");
        }
    } else {
        snprintf(out->socket_path, sizeof(out->socket_path), "/run/robot-bridge/linux-wm.sock");
    }

    char env_path[384];
    get_linux_compositor_env_path(env_path, sizeof(env_path));
    FILE *f = fopen(env_path, "r");
    if (!f) return false;

    char line[512];
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p == '#' || *p == '\0') continue;
        if (strncmp(p, "export ", 7) == 0) {
            p += 7;
            while (*p && isspace((unsigned char)*p)) p++;
        }
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char *k = p;
        size_t kl = strlen(k);
        while (kl > 0 && isspace((unsigned char)k[kl - 1])) k[--kl] = '\0';

        char *v = eq + 1;
        while (*v && isspace((unsigned char)*v)) v++;
        size_t vl = strlen(v);
        while (vl > 0 && isspace((unsigned char)v[vl - 1])) v[--vl] = '\0';
        if (vl >= 2 && ((v[0] == '"' && v[vl - 1] == '"') || (v[0] == '\'' && v[vl - 1] == '\''))) {
            v[vl - 1] = '\0';
            v++;
        }
        if (!v[0]) continue;

        if (strcmp(k, "WAYLAND_DISPLAY") == 0) {
            snprintf(out->wayland_display, sizeof(out->wayland_display), "%s", v);
        } else if (strcmp(k, "DISPLAY") == 0) {
            snprintf(out->x11_display, sizeof(out->x11_display), "%s", v);
        } else if (strcmp(k, "ROBOT_LINUX_WM_SOCKET") == 0 || strcmp(k, "LINUX_WM_SOCKET") == 0) {
            snprintf(out->socket_path, sizeof(out->socket_path), "%s", v);
        }
    }
    fclose(f);
    out->env_loaded = (out->wayland_display[0] != '\0' || out->x11_display[0] != '\0');
    return out->env_loaded;
}

static bool is_process_named_running(const char *target_basename) {
    DIR *dp = opendir("/proc");
    if (!dp) return false;
    struct dirent *de;
    bool found = false;
    while ((de = readdir(dp)) != NULL) {
        if (!isdigit((unsigned char)de->d_name[0])) continue;
        char p[320];
        int n = snprintf(p, sizeof(p), "/proc/%s/cmdline", de->d_name);
        if (n < 0 || (size_t)n >= sizeof(p)) continue;
        int fd = open(p, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        char cmd[512];
        ssize_t r = read(fd, cmd, sizeof(cmd) - 1);
        close(fd);
        if (r <= 0) continue;
        cmd[r] = '\0';
        const char *slash = strrchr(cmd, '/');
        const char *base = slash ? (slash + 1) : cmd;
        if (strcmp(base, target_basename) == 0) {
            found = true;
            break;
        }
    }
    closedir(dp);
    return found;
}

static bool is_linux_compositor_running(const linux_comp_env_t *env) {
    if (!env || !env->env_loaded || !env->socket_path[0]) return false;
    struct stat st;
    if (stat(env->socket_path, &st) != 0 || !S_ISSOCK(st.st_mode)) return false;

    if (env->wayland_display[0]) {
        char wl_sock[384];
        if (env->wayland_display[0] == '/') {
            snprintf(wl_sock, sizeof(wl_sock), "%s", env->wayland_display);
        } else {
            const char *xdg = getenv("XDG_RUNTIME_DIR");
            if (xdg && xdg[0]) {
                int n = snprintf(wl_sock, sizeof(wl_sock), "%s/%s", xdg, env->wayland_display);
                if (n < 0 || (size_t)n >= sizeof(wl_sock)) return false;
            } else {
                int n = snprintf(wl_sock, sizeof(wl_sock), "/run/user/%u/%s",
                                 (unsigned)getuid(), env->wayland_display);
                if (n < 0 || (size_t)n >= sizeof(wl_sock)) return false;
            }
        }
        if (stat(wl_sock, &st) != 0 || !S_ISSOCK(st.st_mode)) return false;
    }

    return is_process_named_running("robot-linux-compositor");
}

/* =========================================================================
 * Native Linux .desktop App Enumeration, Icon Resolution & Launch
 * ========================================================================= */
typedef struct desktop_app {
    char id[128];
    char name[192];
    char comment[256];
    char icon[192];
    char categories[192];
    char startup_wm_class[128];
    char exec_cmd[512];
    char work_dir[256];
    bool terminal;
} desktop_app_t;

typedef struct locale_spec {
    char lang[24];
    char country[24];
    char modifier[24];
} locale_spec_t;

static void parse_locale_spec(const char *override_loc, locale_spec_t *out) {
    memset(out, 0, sizeof(*out));
    char raw[96] = {0};
    if (override_loc && override_loc[0]) {
        snprintf(raw, sizeof(raw), "%s", override_loc);
    } else {
        const char *env = getenv("LC_ALL");
        if (!env || !env[0]) env = getenv("LC_MESSAGES");
        if (!env || !env[0]) env = getenv("LANG");
        if (env && env[0]) snprintf(raw, sizeof(raw), "%s", env);
        else read_locale_conf_fallback(raw, sizeof(raw));
    }
    if (!raw[0] || strcmp(raw, "C") == 0 || strcmp(raw, "POSIX") == 0 ||
        strncmp(raw, "C.", 2) == 0) {
        return;
    }

    /* Extract @modifier */
    char *at = strchr(raw, '@');
    if (at) {
        snprintf(out->modifier, sizeof(out->modifier), "%s", at + 1);
        *at = '\0';
    }
    /* Strip .encoding */
    char *dot = strchr(raw, '.');
    if (dot) *dot = '\0';
    /* Normalize BCP-47 '-' to POSIX '_' */
    for (char *p = raw; *p; p++) {
        if (*p == '-') *p = '_';
    }
    char *us = strchr(raw, '_');
    if (us) {
        *us = '\0';
        snprintf(out->lang, sizeof(out->lang), "%.23s", raw);
        snprintf(out->country, sizeof(out->country), "%.23s", us + 1);
    } else {
        snprintf(out->lang, sizeof(out->lang), "%.23s", raw);
    }
}

/* Returns -1 if key does not match base_key, or priority 0..4 per Freedesktop Desktop Entry Spec. */
static int match_desktop_localized_key(const char *key, const char *base_key,
                                       const locale_spec_t *loc) {
    size_t blen = strlen(base_key);
    if (strncmp(key, base_key, blen) != 0) return -1;
    if (key[blen] == '\0') return 0;
    if (key[blen] != '[') return -1;
    const char *end = strchr(key + blen + 1, ']');
    if (!end || end[1] != '\0') return -1;
    if (!loc || !loc->lang[0]) return -1;

    char tag[80];
    size_t tlen = (size_t)(end - (key + blen + 1));
    if (tlen == 0 || tlen >= sizeof(tag)) return -1;
    memcpy(tag, key + blen + 1, tlen);
    tag[tlen] = '\0';

    char cand[80];
    if (loc->country[0] && loc->modifier[0]) {
        snprintf(cand, sizeof(cand), "%s_%s@%s", loc->lang, loc->country, loc->modifier);
        if (strcmp(tag, cand) == 0) return 4;
    }
    if (loc->country[0]) {
        snprintf(cand, sizeof(cand), "%s_%s", loc->lang, loc->country);
        if (strcmp(tag, cand) == 0) return 3;
    }
    if (loc->modifier[0]) {
        snprintf(cand, sizeof(cand), "%s@%s", loc->lang, loc->modifier);
        if (strcmp(tag, cand) == 0) return 2;
    }
    if (strcmp(tag, loc->lang) == 0) return 1;
    return -1;
}

static bool executable_exists_in_path(const char *prog) {
    if (!prog || !prog[0]) return false;
    if (strchr(prog, '/')) {
        return access(prog, X_OK) == 0;
    }
    const char *path_env = getenv("PATH");
    if (!path_env || !path_env[0]) path_env = "/usr/local/bin:/usr/bin:/bin";
    const char *p = path_env;
    while (*p) {
        const char *colon = strchr(p, ':');
        size_t dlen = colon ? (size_t)(colon - p) : strlen(p);
        if (dlen > 0 && dlen < 320) {
            char full[512];
            int n = snprintf(full, sizeof(full), "%.*s/%s", (int)dlen, p, prog);
            if (n > 0 && (size_t)n < sizeof(full) && access(full, X_OK) == 0) {
                return true;
            }
        }
        if (!colon) break;
        p = colon + 1;
    }
    return false;
}

static bool parse_desktop_file(const char *path, const char *id,
                               const locale_spec_t *loc, desktop_app_t *app) {
    memset(app, 0, sizeof(*app));
    FILE *f = fopen(path, "r");
    if (!f) return false;

    bool in_entry = false;
    bool is_app = false;
    bool no_display = false;
    bool hidden = false;
    int name_prio = -1;
    int comment_prio = -1;
    char try_exec[256] = {0};
    char line[1024];

    while (fgets(line, sizeof(line), f)) {
        size_t l = strlen(line);
        while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = '\0';
        if (l == 0 || line[0] == '#') continue;
        if (line[0] == '[') {
            in_entry = (strcmp(line, "[Desktop Entry]") == 0);
            continue;
        }
        if (!in_entry) continue;

        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *k = line;
        const char *v = eq + 1;

        if (strcmp(k, "Type") == 0) {
            is_app = (strcmp(v, "Application") == 0);
        } else if (strcmp(k, "NoDisplay") == 0) {
            no_display = (strcasecmp(v, "true") == 0);
        } else if (strcmp(k, "Hidden") == 0) {
            hidden = (strcasecmp(v, "true") == 0);
        } else if (strcmp(k, "Terminal") == 0) {
            app->terminal = (strcasecmp(v, "true") == 0);
        } else if (strcmp(k, "Icon") == 0 && !app->icon[0]) {
            snprintf(app->icon, sizeof(app->icon), "%s", v);
        } else if (strcmp(k, "Categories") == 0 && !app->categories[0]) {
            snprintf(app->categories, sizeof(app->categories), "%s", v);
        } else if (strcmp(k, "StartupWMClass") == 0 && !app->startup_wm_class[0]) {
            snprintf(app->startup_wm_class, sizeof(app->startup_wm_class), "%s", v);
        } else if (strcmp(k, "Exec") == 0 && !app->exec_cmd[0]) {
            snprintf(app->exec_cmd, sizeof(app->exec_cmd), "%s", v);
        } else if (strcmp(k, "Path") == 0 && !app->work_dir[0]) {
            snprintf(app->work_dir, sizeof(app->work_dir), "%s", v);
        } else if (strcmp(k, "TryExec") == 0 && !try_exec[0]) {
            snprintf(try_exec, sizeof(try_exec), "%s", v);
        } else {
            int np = match_desktop_localized_key(k, "Name", loc);
            if (np > name_prio) {
                name_prio = np;
                snprintf(app->name, sizeof(app->name), "%s", v);
            } else {
                int cp = match_desktop_localized_key(k, "Comment", loc);
                if (cp > comment_prio) {
                    comment_prio = cp;
                    snprintf(app->comment, sizeof(app->comment), "%s", v);
                }
            }
        }
    }
    fclose(f);

    if (!is_app || no_display || hidden || !app->name[0] || !app->exec_cmd[0]) {
        return false;
    }
    if (try_exec[0] && !executable_exists_in_path(try_exec)) {
        return false;
    }
    snprintf(app->id, sizeof(app->id), "%s", id);
    return true;
}

static int cmp_desktop_app(const void *a, const void *b) {
    const desktop_app_t *da = (const desktop_app_t *)a;
    const desktop_app_t *db = (const desktop_app_t *)b;
    int r = strcasecmp(da->name, db->name);
    if (r != 0) return r;
    return strcmp(da->id, db->id);
}

static int collect_desktop_apps(bool include_terminal, const char *locale_override,
                                desktop_app_t **out_apps) {
    locale_spec_t loc;
    parse_locale_spec(locale_override, &loc);

    const char *xdg_data = getenv("XDG_DATA_HOME");
    const char *home = getenv("HOME");
    char user_dir[384] = {0};
    if (xdg_data && xdg_data[0]) {
        snprintf(user_dir, sizeof(user_dir), "%s/applications", xdg_data);
    } else if (home && home[0]) {
        snprintf(user_dir, sizeof(user_dir), "%s/.local/share/applications", home);
    }
    const char *dirs[4] = {
        user_dir[0] ? user_dir : NULL,
        "/usr/local/share/applications",
        "/usr/share/applications",
        "/var/lib/flatpak/exports/share/applications",
    };

    desktop_app_t *apps = NULL;
    int count = 0, cap = 0;

    char **seen = NULL;
    int seen_n = 0, seen_cap = 0;

    for (int d = 0; d < 4; d++) {
        if (!dirs[d]) continue;
        DIR *dp = opendir(dirs[d]);
        if (!dp) continue;
        struct dirent *de;
        while ((de = readdir(dp)) != NULL) {
            const char *fn = de->d_name;
            size_t flen = strlen(fn);
            if (flen <= 8 || strcmp(fn + flen - 8, ".desktop") != 0) continue;
            if (strncmp(fn, "waydroid.", 9) == 0 || strcmp(fn, "Waydroid.desktop") == 0) continue;

            /* Skip if already seen in higher-priority dir (even if Hidden/NoDisplay there) */
            bool dup = false;
            for (int i = 0; i < seen_n; i++) {
                if (strcmp(seen[i], fn) == 0) { dup = true; break; }
            }
            if (dup) continue;

            if (seen_n == seen_cap) {
                int ncap = seen_cap ? seen_cap * 2 : 64;
                char **ns = realloc(seen, (size_t)ncap * sizeof(*ns));
                if (ns) { seen = ns; seen_cap = ncap; }
            }
            if (seen_n < seen_cap) {
                char *copy = strdup(fn);
                if (copy) seen[seen_n++] = copy;
            }

            char full[768];
            int n = snprintf(full, sizeof(full), "%s/%s", dirs[d], fn);
            if (n < 0 || (size_t)n >= sizeof(full)) continue;
            desktop_app_t item;
            if (!parse_desktop_file(full, fn, &loc, &item)) continue;
            if (item.terminal && !include_terminal) continue;

            if (count == cap) {
                int ncap = cap ? cap * 2 : 32;
                desktop_app_t *na = realloc(apps, (size_t)ncap * sizeof(*na));
                if (!na) break;
                apps = na;
                cap = ncap;
            }
            apps[count++] = item;
        }
        closedir(dp);
    }

    for (int i = 0; i < seen_n; i++) free(seen[i]);
    free(seen);

    if (count > 1) {
        qsort(apps, (size_t)count, sizeof(*apps), cmp_desktop_app);
    }
    *out_apps = apps;
    return count;
}

/* =========================================================================
 * Freedesktop App Icon Resolution, SVG Rasterization & Base64 Encoding
 * ========================================================================= */
#define ICON_MAX_RAW_BYTES (180 * 1024)

static bool file_is_readable_regular(const char *path, size_t max_bytes) {
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    if (st.st_size <= 0) return false;
    if (max_bytes > 0 && (size_t)st.st_size > max_bytes) return false;
    return access(path, R_OK) == 0;
}

static bool has_suffix_ci(const char *s, const char *suf) {
    size_t sl = strlen(s), fl = strlen(suf);
    if (sl < fl) return false;
    return strcasecmp(s + sl - fl, suf) == 0;
}

static void strip_icon_ext(const char *name, char *stem, size_t stem_sz) {
    snprintf(stem, stem_sz, "%s", name);
    static const char *kExts[] = { ".png", ".svg", ".svgz", ".xpm", ".jpg", ".jpeg", ".webp" };
    for (size_t i = 0; i < sizeof(kExts) / sizeof(kExts[0]); i++) {
        if (has_suffix_ci(stem, kExts[i])) {
            stem[strlen(stem) - strlen(kExts[i])] = '\0';
            break;
        }
    }
}

static void read_gtk_icon_theme(char *out, size_t out_sz) {
    out[0] = '\0';
    const char *home = getenv("HOME");
    if (!home || !home[0]) return;
    char path[448];
    int n = snprintf(path, sizeof(path), "%s/.config/gtk-3.0/settings.ini", home);
    if (n < 0 || (size_t)n >= sizeof(path)) return;
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "gtk-icon-theme-name", 19) == 0) {
            char *eq = strchr(line, '=');
            if (eq) {
                char *v = eq + 1;
                while (*v && isspace((unsigned char)*v)) v++;
                size_t vl = strlen(v);
                while (vl > 0 && isspace((unsigned char)v[vl - 1])) v[--vl] = '\0';
                if (*v && !strchr(v, '/')) {
                    snprintf(out, out_sz, "%s", v);
                }
                break;
            }
        }
    }
    fclose(f);
}

static void add_unique_theme(char themes[][64], int *count, int max_n, const char *name) {
    if (!name || !name[0] || name[0] == '.' || strchr(name, '/')) return;
    if (strcmp(name, "locolor") == 0 || strcmp(name, "default.kde4") == 0) return;
    for (int i = 0; i < *count; i++) {
        if (strcmp(themes[i], name) == 0) return;
    }
    if (*count < max_n) {
        snprintf(themes[*count], 64, "%s", name);
        (*count)++;
    }
}

static bool try_icon_png_in_sizes(const char *const *base_dirs, int n_bases,
                                  const char themes[][64], int n_themes,
                                  const int *sizes, int n_sizes,
                                  const char *const *cats, int n_cats,
                                  const char *stem, char *out_path, size_t out_sz) {
    for (int ci = 0; ci < n_cats; ci++) {
        for (int si = 0; si < n_sizes; si++) {
            int sz = sizes[si];
            for (int ti = 0; ti < n_themes; ti++) {
                for (int bi = 0; bi < n_bases; bi++) {
                    if (!base_dirs[bi] || !base_dirs[bi][0]) continue;
                    int n = snprintf(out_path, out_sz, "%s/%s/%dx%d/%s/%s.png",
                                     base_dirs[bi], themes[ti], sz, sz, cats[ci], stem);
                    if (n > 0 && (size_t)n < out_sz &&
                        file_is_readable_regular(out_path, ICON_MAX_RAW_BYTES)) {
                        return true;
                    }
                    n = snprintf(out_path, out_sz, "%s/%s/%s/%d/%s.png",
                                 base_dirs[bi], themes[ti], cats[ci], sz, stem);
                    if (n > 0 && (size_t)n < out_sz &&
                        file_is_readable_regular(out_path, ICON_MAX_RAW_BYTES)) {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

static bool try_icon_svg_in_themes(const char *const *base_dirs, int n_bases,
                                   const char themes[][64], int n_themes,
                                   const char *const *cats, int n_cats,
                                   const char *stem, bool symbolic_suffix,
                                   char *out_path, size_t out_sz) {
    static const char *kSvgSubdirs[] = { "scalable", "128x128", "64x64", "48x48", "96x96", "32x32" };
    static const char *kCatFirstDirs[] = { "scalable", "64", "48", "128", "32" };
    const char *suffix = symbolic_suffix ? "-symbolic.svg" : ".svg";

    for (int ci = 0; ci < n_cats; ci++) {
        for (int ti = 0; ti < n_themes; ti++) {
            for (int bi = 0; bi < n_bases; bi++) {
                if (!base_dirs[bi] || !base_dirs[bi][0]) continue;
                if (symbolic_suffix) {
                    int n = snprintf(out_path, out_sz, "%s/%s/symbolic/%s/%s%s",
                                     base_dirs[bi], themes[ti], cats[ci], stem, suffix);
                    if (n > 0 && (size_t)n < out_sz && file_is_readable_regular(out_path, 0)) {
                        return true;
                    }
                }
                for (size_t s = 0; s < sizeof(kSvgSubdirs) / sizeof(kSvgSubdirs[0]); s++) {
                    int n = snprintf(out_path, out_sz, "%s/%s/%s/%s/%s%s",
                                     base_dirs[bi], themes[ti], kSvgSubdirs[s], cats[ci], stem, suffix);
                    if (n > 0 && (size_t)n < out_sz && file_is_readable_regular(out_path, 0)) {
                        return true;
                    }
                }
                for (size_t s = 0; s < sizeof(kCatFirstDirs) / sizeof(kCatFirstDirs[0]); s++) {
                    int n = snprintf(out_path, out_sz, "%s/%s/%s/%s/%s%s",
                                     base_dirs[bi], themes[ti], cats[ci], kCatFirstDirs[s], stem, suffix);
                    if (n > 0 && (size_t)n < out_sz && file_is_readable_regular(out_path, 0)) {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

static bool resolve_icon_path(const char *icon_name, int target_size,
                              char *out_path, size_t out_sz) {
    if (!icon_name || !icon_name[0] || strstr(icon_name, "..")) return false;
    out_path[0] = '\0';

    /* 1. Absolute path */
    if (icon_name[0] == '/') {
        if (file_is_readable_regular(icon_name, 0)) {
            snprintf(out_path, out_sz, "%s", icon_name);
            return true;
        }
        return false;
    }

    char stem[256];
    strip_icon_ext(icon_name, stem, sizeof(stem));
    if (!stem[0] || strchr(stem, '/')) return false;

    const char *xdg_data = getenv("XDG_DATA_HOME");
    const char *home = getenv("HOME");
    char user_icons1[384] = {0}, user_icons2[384] = {0}, user_pixmaps[384] = {0};
    if (xdg_data && xdg_data[0]) {
        snprintf(user_icons1, sizeof(user_icons1), "%s/icons", xdg_data);
        snprintf(user_pixmaps, sizeof(user_pixmaps), "%s/pixmaps", xdg_data);
    } else if (home && home[0]) {
        snprintf(user_icons1, sizeof(user_icons1), "%s/.local/share/icons", home);
        snprintf(user_pixmaps, sizeof(user_pixmaps), "%s/.local/share/pixmaps", home);
    }
    if (home && home[0]) {
        snprintf(user_icons2, sizeof(user_icons2), "%s/.icons", home);
    }

    const char *base_dirs[5] = {
        user_icons1[0] ? user_icons1 : NULL,
        user_icons2[0] ? user_icons2 : NULL,
        "/usr/local/share/icons",
        "/usr/share/icons",
        "/var/lib/flatpak/exports/share/icons",
    };

    char themes[24][64];
    int n_themes = 0;
    char gtk_theme[64];
    read_gtk_icon_theme(gtk_theme, sizeof(gtk_theme));
    if (gtk_theme[0]) add_unique_theme(themes, &n_themes, 24, gtk_theme);
    static const char *kPrefThemes[] = {
        "hicolor", "Papirus", "Papirus-Dark", "Adwaita",
        "breeze", "breeze-dark", "Tela", "Numix", "gnome", "oxygen", "default"
    };
    for (size_t i = 0; i < sizeof(kPrefThemes) / sizeof(kPrefThemes[0]); i++) {
        add_unique_theme(themes, &n_themes, 24, kPrefThemes[i]);
    }
    /* Discover any additional installed icon themes in /usr/share/icons */
    DIR *id = opendir("/usr/share/icons");
    if (id) {
        struct dirent *de;
        while ((de = readdir(id)) != NULL && n_themes < 24) {
            if (de->d_name[0] == '.') continue;
            add_unique_theme(themes, &n_themes, 24, de->d_name);
        }
        closedir(id);
    }

    static const char *kCats[] = {
        "apps", "categories", "places", "devices", "actions", "mimetypes", "status"
    };
    const int n_cats = (int)(sizeof(kCats) / sizeof(kCats[0]));

    /* Order high-res PNG sizes closest to requested target_size (>= 48px) */
    int hi_sizes[7] = { 128, 192, 256, 96, 64, 48, 512 };
    if (target_size <= 64) {
        int alt[7] = { 64, 96, 128, 48, 192, 256, 512 };
        memcpy(hi_sizes, alt, sizeof(hi_sizes));
    } else if (target_size >= 192) {
        int alt[7] = { 256, 192, 128, 512, 96, 64, 48 };
        memcpy(hi_sizes, alt, sizeof(hi_sizes));
    }

    /* Tier 1: High-res PNGs (>= 48px) */
    if (try_icon_png_in_sizes(base_dirs, 5, themes, n_themes, hi_sizes, 7, kCats, n_cats,
                              stem, out_path, out_sz)) {
        return true;
    }

    /* Tier 2: Scalable / high-res SVG in icon themes */
    if (try_icon_svg_in_themes(base_dirs, 5, themes, n_themes, kCats, n_cats,
                               stem, false, out_path, out_sz)) {
        return true;
    }

    /* Tier 3: Pixmaps */
    const char *pix_dirs[3] = {
        user_pixmaps[0] ? user_pixmaps : NULL,
        "/usr/local/share/pixmaps",
        "/usr/share/pixmaps",
    };
    for (int i = 0; i < 3; i++) {
        if (!pix_dirs[i]) continue;
        int n = snprintf(out_path, out_sz, "%s/%s.png", pix_dirs[i], stem);
        if (n > 0 && (size_t)n < out_sz && file_is_readable_regular(out_path, ICON_MAX_RAW_BYTES)) {
            return true;
        }
        n = snprintf(out_path, out_sz, "%s/%s.svg", pix_dirs[i], stem);
        if (n > 0 && (size_t)n < out_sz && file_is_readable_regular(out_path, 0)) {
            return true;
        }
        n = snprintf(out_path, out_sz, "%s/%s", pix_dirs[i], icon_name);
        if (n > 0 && (size_t)n < out_sz && file_is_readable_regular(out_path, ICON_MAX_RAW_BYTES)) {
            return true;
        }
    }

    /* Tier 4: Smaller PNGs (< 48px) */
    const int lo_sizes[5] = { 36, 32, 24, 22, 16 };
    if (try_icon_png_in_sizes(base_dirs, 5, themes, n_themes, lo_sizes, 5, kCats, n_cats,
                              stem, out_path, out_sz)) {
        return true;
    }

    /* Tier 5: Symbolic SVG fallback */
    if (try_icon_svg_in_themes(base_dirs, 5, themes, n_themes, kCats, n_cats,
                               stem, true, out_path, out_sz)) {
        return true;
    }

    out_path[0] = '\0';
    return false;
}

static bool read_binary_file_capped(const char *path, size_t max_bytes,
                                    uint8_t **out_buf, size_t *out_len) {
    *out_buf = NULL;
    *out_len = 0;
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) return false;
    if ((size_t)st.st_size > max_bytes) return false;

    FILE *f = fopen(path, "rb");
    if (!f) return false;
    size_t sz = (size_t)st.st_size;
    uint8_t *buf = malloc(sz);
    if (!buf) {
        fclose(f);
        return false;
    }
    size_t got = fread(buf, 1, sz, f);
    fclose(f);
    if (got != sz) {
        free(buf);
        return false;
    }
    *out_buf = buf;
    *out_len = sz;
    return true;
}

static bool parse_png_dimensions(const uint8_t *data, size_t len, int *w_out, int *h_out) {
    static const uint8_t kPngSig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    if (len < 24 || memcmp(data, kPngSig, 8) != 0 || memcmp(data + 12, "IHDR", 4) != 0) {
        return false;
    }
    uint32_t w = ((uint32_t)data[16] << 24) | ((uint32_t)data[17] << 16) |
                 ((uint32_t)data[18] << 8)  | (uint32_t)data[19];
    uint32_t h = ((uint32_t)data[20] << 24) | ((uint32_t)data[21] << 16) |
                 ((uint32_t)data[22] << 8)  | (uint32_t)data[23];
    if (w_out) *w_out = (int)w;
    if (h_out) *h_out = (int)h;
    return (w > 0 && h > 0);
}

static uint64_t fnv1a_64_str(const char *s) {
    uint64_t h = 14695981039346656037ULL;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= (uint64_t)(*p);
        h *= 1099511628211ULL;
    }
    return h;
}

static bool rasterize_svg_to_png(const char *svg_path, int size,
                                 uint8_t **out_buf, size_t *out_len) {
    struct stat st;
    if (stat(svg_path, &st) != 0) return false;

    const char *xdg = getenv("XDG_RUNTIME_DIR");
    char cache_dir[320];
    if (xdg && xdg[0]) {
        snprintf(cache_dir, sizeof(cache_dir), "%s/robot-bridge-icon-cache", xdg);
    } else {
        snprintf(cache_dir, sizeof(cache_dir), "/tmp/robot-bridge-icon-cache-%u", (unsigned)getuid());
    }
    mkdir(cache_dir, 0700);

    uint64_t h = fnv1a_64_str(svg_path);
    char cache_path[448], tmp_path[512];
    int n = snprintf(cache_path, sizeof(cache_path), "%s/%016llx_%lld_%lld_%d.png",
                     cache_dir, (unsigned long long)h,
                     (long long)st.st_mtime, (long long)st.st_size, size);
    if (n < 0 || (size_t)n >= sizeof(cache_path)) return false;

    if (read_binary_file_capped(cache_path, ICON_MAX_RAW_BYTES, out_buf, out_len)) {
        if (parse_png_dimensions(*out_buf, *out_len, NULL, NULL)) {
            return true;
        }
        free(*out_buf);
        *out_buf = NULL;
        *out_len = 0;
    }

    if (!executable_exists_in_path("rsvg-convert")) return false;

    n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%ld.%lu",
                 cache_path, (long)getpid(), (unsigned long)pthread_self());
    if (n < 0 || (size_t)n >= sizeof(tmp_path)) return false;

    char sz_str[16];
    snprintf(sz_str, sizeof(sz_str), "%d", size);
    char *argv[] = {
        "rsvg-convert", "-w", sz_str, "-h", sz_str, "-a", "-f", "png",
        "-o", tmp_path, (char *)svg_path, NULL
    };
    if (!bridge_exec_quiet(argv)) {
        unlink(tmp_path);
        return false;
    }

    if (rename(tmp_path, cache_path) != 0) {
        /* Fallback: read tmp_path directly if rename raced */
        bool ok = read_binary_file_capped(tmp_path, ICON_MAX_RAW_BYTES, out_buf, out_len);
        unlink(tmp_path);
        if (!ok) return false;
        if (!parse_png_dimensions(*out_buf, *out_len, NULL, NULL)) {
            free(*out_buf);
            *out_buf = NULL;
            *out_len = 0;
            return false;
        }
        return true;
    }

    if (!read_binary_file_capped(cache_path, ICON_MAX_RAW_BYTES, out_buf, out_len)) {
        unlink(cache_path);
        return false;
    }
    if (!parse_png_dimensions(*out_buf, *out_len, NULL, NULL)) {
        free(*out_buf);
        *out_buf = NULL;
        *out_len = 0;
        unlink(cache_path);
        return false;
    }
    return true;
}

static bool lookup_icon_name_for_app_id(const char *app_id, char *icon_out, size_t icon_sz) {
    if (!app_id || !app_id[0]) return false;
    icon_out[0] = '\0';

    desktop_app_t *apps = NULL;
    int n = collect_desktop_apps(true, NULL, &apps);

    char with_ext[160];
    snprintf(with_ext, sizeof(with_ext), "%s.desktop", app_id);

    /* Pass 1: exact desktop id or <app_id>.desktop */
    for (int i = 0; i < n; i++) {
        if (strcmp(apps[i].id, app_id) == 0 || strcasecmp(apps[i].id, with_ext) == 0) {
            if (apps[i].icon[0]) {
                snprintf(icon_out, icon_sz, "%s", apps[i].icon);
                free(apps);
                return true;
            }
        }
    }
    /* Pass 2: StartupWMClass match */
    for (int i = 0; i < n; i++) {
        if (apps[i].startup_wm_class[0] && strcasecmp(apps[i].startup_wm_class, app_id) == 0) {
            if (apps[i].icon[0]) {
                snprintf(icon_out, icon_sz, "%s", apps[i].icon);
                free(apps);
                return true;
            }
        }
    }
    /* Pass 3: desktop stem or Exec binary basename match */
    for (int i = 0; i < n; i++) {
        size_t idlen = strlen(apps[i].id);
        if (idlen > 8 && strncasecmp(apps[i].id, app_id, idlen - 8) == 0 &&
            strlen(app_id) == idlen - 8) {
            if (apps[i].icon[0]) {
                snprintf(icon_out, icon_sz, "%s", apps[i].icon);
                free(apps);
                return true;
            }
        }
        /* Compare first token basename of Exec */
        const char *e = apps[i].exec_cmd;
        while (*e && isspace((unsigned char)*e)) e++;
        const char *sp = e;
        while (*sp && !isspace((unsigned char)*sp)) sp++;
        char tok[256];
        size_t tl = (size_t)(sp - e);
        if (tl > 0 && tl < sizeof(tok)) {
            memcpy(tok, e, tl);
            tok[tl] = '\0';
            const char *sl = strrchr(tok, '/');
            const char *ebase = sl ? (sl + 1) : tok;
            if (strcasecmp(ebase, app_id) == 0 && apps[i].icon[0]) {
                snprintf(icon_out, icon_sz, "%s", apps[i].icon);
                free(apps);
                return true;
            }
        }
    }
    free(apps);

    /* Fallback: strip .desktop and use directly as icon name */
    snprintf(icon_out, icon_sz, "%s", app_id);
    if (has_suffix_ci(icon_out, ".desktop")) {
        icon_out[strlen(icon_out) - 8] = '\0';
    }
    return icon_out[0] != '\0';
}

/* =========================================================================
 * App Launching inside robot-linux-compositor (Wayland / XWayland)
 * ========================================================================= */
static bool tokenize_desktop_exec(const char *exec_line, char *buf, size_t buf_sz,
                                  char *argv[], int max_args) {
    if (!exec_line || !exec_line[0] || max_args < 2) return false;
    int argc = 0;
    size_t bi = 0;
    const char *p = exec_line;

    while (*p && argc + 1 < max_args) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;

        char *tok_start = buf + bi;
        char quote = 0;
        while (*p) {
            if (!quote && isspace((unsigned char)*p)) break;
            if (!quote && (*p == '"' || *p == '\'')) {
                quote = *p++;
                continue;
            }
            if (quote && *p == quote) {
                quote = 0;
                p++;
                continue;
            }
            if (*p == '\\' && p[1]) {
                p++;
            }
            if (bi + 2 < buf_sz) buf[bi++] = *p;
            p++;
        }
        if (bi + 1 < buf_sz) buf[bi++] = '\0';
        else break;

        /* Strip freedesktop Exec field codes (%f, %F, %u, %U, %i, %c, %k, etc.) */
        if (tok_start[0] == '%' && tok_start[1] != '\0' && tok_start[2] == '\0') {
            if (tok_start[1] == '%') {
                tok_start[1] = '\0';
            } else {
                continue;
            }
        }
        if (tok_start[0]) {
            argv[argc++] = tok_start;
        }
    }
    argv[argc] = NULL;
    return argc > 0;
}

typedef struct launch_opts {
    bool allow_xwayland;
    bool has_scale;
    double scale;
    bool terminal;
    char cwd[256];
    char **extra_args;
    int extra_argc;
    char **env_keys;
    char **env_vals;
    int env_count;
} launch_opts_t;

static void launch_opts_free(launch_opts_t *o) {
    if (!o) return;
    for (int i = 0; i < o->extra_argc; i++) free(o->extra_args[i]);
    free(o->extra_args);
    for (int i = 0; i < o->env_count; i++) {
        free(o->env_keys[i]);
        free(o->env_vals[i]);
    }
    free(o->env_keys);
    free(o->env_vals);
    memset(o, 0, sizeof(*o));
}

static void parse_launch_opts(const char *req_json, launch_opts_t *o) {
    memset(o, 0, sizeof(*o));
    o->allow_xwayland = true;
    json_get_bool(req_json, "allowXwayland", &o->allow_xwayland);
    json_get_bool(req_json, "terminal", &o->terminal);
    double sc = 0.0;
    if (json_get_double(req_json, "scale", &sc) && sc >= 0.5 && sc <= 4.0) {
        o->has_scale = true;
        o->scale = sc;
    }
    json_get_string(req_json, "cwd", o->cwd, sizeof(o->cwd));
    const char *args_v = json_obj_find_val(req_json, "args");
    if (args_v && *args_v == '[') {
        o->extra_argc = json_parse_string_array(args_v, &o->extra_args, 64);
    }
    const char *env_v = json_obj_find_val(req_json, "extraEnv");
    if (env_v && *env_v == '{') {
        o->env_count = json_parse_string_map(env_v, &o->env_keys, &o->env_vals, 64);
    }
}

static bool valid_env_key(const char *k) {
    if (!k || !k[0]) return false;
    if (!(isalpha((unsigned char)k[0]) || k[0] == '_')) return false;
    for (const char *p = k + 1; *p; p++) {
        if (!(isalnum((unsigned char)*p) || *p == '_')) return false;
    }
    /* Never allow overriding compositor isolation vars back to robot-wm */
    if (strcmp(k, "WAYLAND_DISPLAY") == 0 ||
        strcmp(k, "WAYLAND_SOCKET") == 0 ||
        strcmp(k, "ROBOT_WM_WAYLAND_DISPLAY") == 0) {
        return false;
    }
    return true;
}

static bool pick_terminal_emulator(const char **bin_out, const char **flag_out) {
    static const struct { const char *bin; const char *flag; } kTerms[] = {
        { "foot",           "--" },
        { "kitty",          "--" },
        { "alacritty",      "-e" },
        { "konsole",        "-e" },
        { "xfce4-terminal", "-x" },
        { "lxterminal",     "-e" },
        { "gnome-terminal", "--" },
        { "xterm",          "-e" },
    };
    for (size_t i = 0; i < sizeof(kTerms) / sizeof(kTerms[0]); i++) {
        if (executable_exists_in_path(kTerms[i].bin)) {
            *bin_out = kTerms[i].bin;
            *flag_out = kTerms[i].flag;
            return true;
        }
    }
    return false;
}

static pid_t spawn_detached_in_linux_compositor(const bridge_ctx_t *ctx,
                                                char *const argv[],
                                                const launch_opts_t *opts,
                                                linux_comp_env_t *used_env,
                                                char *err_out, size_t err_sz) {
    if (!argv || !argv[0]) {
        if (err_out) snprintf(err_out, err_sz, "empty command");
        return -1;
    }

    linux_comp_env_t cenv;
    if (!read_linux_compositor_env(ctx, &cenv)) {
        if (err_out) snprintf(err_out, err_sz, "robot-linux-compositor not running");
        return -1;
    }

    const char *wm_wl = getenv("ROBOT_WM_WAYLAND_DISPLAY");
    if (wm_wl && wm_wl[0] && cenv.wayland_display[0] &&
        strcmp(cenv.wayland_display, wm_wl) == 0) {
        if (err_out) snprintf(err_out, err_sz, "refusing to launch onto robot-wm display");
        return -1;
    }

    bool allow_xwayland = opts ? opts->allow_xwayland : true;
    if (!allow_xwayland) {
        if (!cenv.wayland_display[0]) {
            if (err_out) snprintf(err_out, err_sz, "wayland display not available");
            return -1;
        }
    } else if (!cenv.wayland_display[0] && !cenv.x11_display[0]) {
        if (err_out) snprintf(err_out, err_sz, "robot-linux-compositor displays unavailable");
        return -1;
    }

    /* Assemble final argv (wrapping in terminal emulator if Terminal=true) */
    char *final_argv[128];
    int fargc = 0;
    if (opts && opts->terminal) {
        const char *tbin = NULL, *tflag = NULL;
        if (!pick_terminal_emulator(&tbin, &tflag)) {
            if (err_out) snprintf(err_out, err_sz, "no terminal emulator found");
            return -1;
        }
        final_argv[fargc++] = (char *)tbin;
        final_argv[fargc++] = (char *)tflag;
    }
    for (int i = 0; argv[i] && fargc + 1 < 127; i++) {
        final_argv[fargc++] = argv[i];
    }
    if (opts) {
        for (int i = 0; i < opts->extra_argc && fargc + 1 < 127; i++) {
            final_argv[fargc++] = opts->extra_args[i];
        }
    }
    final_argv[fargc] = NULL;

    if (used_env) *used_env = cenv;

    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) < 0) {
        if (err_out) snprintf(err_out, err_sz, "pipe failed");
        return -1;
    }

    pid_t mid = fork();
    if (mid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        if (err_out) snprintf(err_out, err_sz, "fork failed");
        return -1;
    }
    if (mid == 0) {
        close(pfd[0]);
        setsid();
        pid_t child = fork();
        if (child < 0) {
            pid_t err_pid = -1;
            ssize_t w = write(pfd[1], &err_pid, sizeof(err_pid));
            (void)w;
            _exit(1);
        }
        if (child > 0) {
            ssize_t w = write(pfd[1], &child, sizeof(child));
            (void)w;
            _exit(0);
        }
        close(pfd[1]);

        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }

        /* Re-read robot-linux-compositor.env right before execvp() and explicitly
         * isolate WAYLAND_DISPLAY/DISPLAY from robot-wm's physical display. */
        unsetenv("WAYLAND_DISPLAY");
        unsetenv("WAYLAND_SOCKET");
        unsetenv("DISPLAY");

        linux_comp_env_t live_env;
        if (read_linux_compositor_env(ctx, &live_env)) {
            cenv = live_env;
        }

        if (cenv.wayland_display[0]) {
            setenv("WAYLAND_DISPLAY", cenv.wayland_display, 1);
        }

        if (allow_xwayland) {
            if (cenv.x11_display[0]) {
                setenv("DISPLAY", cenv.x11_display, 1);
            }
            setenv("GDK_BACKEND", "wayland,x11", 1);
            setenv("QT_QPA_PLATFORM", "wayland;xcb", 1);
            setenv("QT_WAYLAND_DISABLE_WINDOWDECORATION", "1", 1);
            setenv("SDL_VIDEODRIVER", "wayland,x11", 1);
            setenv("MOZ_ENABLE_WAYLAND", "1", 1);
            setenv("ELECTRON_OZONE_PLATFORM_HINT", "auto", 1);
            setenv("_JAVA_AWT_WM_NONREPARENTING", "1", 1);
        } else {
            if (!cenv.wayland_display[0]) _exit(126);
            setenv("GDK_BACKEND", "wayland", 1);
            setenv("QT_QPA_PLATFORM", "wayland", 1);
            setenv("QT_WAYLAND_DISABLE_WINDOWDECORATION", "1", 1);
            setenv("SDL_VIDEODRIVER", "wayland", 1);
            setenv("MOZ_ENABLE_WAYLAND", "1", 1);
            setenv("ELECTRON_OZONE_PLATFORM_HINT", "wayland", 1);
            setenv("_JAVA_AWT_WM_NONREPARENTING", "1", 1);
        }

        /* Clear external host IM modules so GTK/Qt/SDL/GLFW/X11 clients do not
         * bypass robot-linux-compositor's native Wayland text-input-v3/v1. */
        unsetenv("GTK_IM_MODULE");
        unsetenv("QT_IM_MODULE");
        unsetenv("QT_IM_MODULES");
        unsetenv("SDL_IM_MODULE");
        unsetenv("GLFW_IM_MODULE");
        unsetenv("XMODIFIERS");
        unsetenv("INPUT_METHOD");
        unsetenv("IMSETTINGS_MODULE");
        unsetenv("DefaultIMModule");

        /* Clear inherited toolkit scale overrides.
         * Native Wayland apps receive per-window scale directly from robot-linux-compositor
         * via wp_fractional_scale_v1 / wl_surface.preferred_buffer_scale / wl_output.scale;
         * exporting QT_SCALE_FACTOR on top of Wayland fractional scale causes Qt6 apps
         * (e.g. Konsole) to double-scale (scale * scale = 9x on inner display). */
        unsetenv("QT_SCALE_FACTOR");
        unsetenv("GDK_SCALE");
        unsetenv("GDK_DPI_SCALE");

        if (opts && opts->has_scale) {
            int cursor_sz = (int)lround(24.0 * opts->scale);
            if (cursor_sz < 16) cursor_sz = 16;
            char b[32];
            snprintf(b, sizeof(b), "%.2f", opts->scale);
            setenv("ROBOT_APP_SCALE", b, 1);
            snprintf(b, sizeof(b), "%d", cursor_sz);
            setenv("XCURSOR_SIZE", b, 1);
        }

        if (opts) {
            for (int i = 0; i < opts->env_count; i++) {
                if (valid_env_key(opts->env_keys[i])) {
                    setenv(opts->env_keys[i], opts->env_vals[i], 1);
                }
            }
            if (opts->cwd[0]) {
                if (chdir(opts->cwd) != 0) {
                    /* ignore invalid cwd and continue in default dir */
                }
            }
        }

        execvp(final_argv[0], final_argv);
        _exit(127);
    }

    close(pfd[1]);
    pid_t launched = -1;
    ssize_t r = read(pfd[0], &launched, sizeof(launched));
    (void)r;
    close(pfd[0]);
    int st = 0;
    while (waitpid(mid, &st, 0) < 0 && errno == EINTR) {}
    if (launched <= 0 && err_out && !err_out[0]) {
        snprintf(err_out, err_sz, "spawn failed");
    }
    return launched;
}

static pid_t launch_desktop_app_by_id(const bridge_ctx_t *ctx, const char *desktop_id,
                                      const launch_opts_t *req_opts,
                                      linux_comp_env_t *used_env,
                                      char *err_out, size_t err_sz) {
    if (!desktop_id || !desktop_id[0] || strchr(desktop_id, '/')) {
        if (err_out) snprintf(err_out, err_sz, "invalid appId");
        return -1;
    }

    char with_ext[160];
    snprintf(with_ext, sizeof(with_ext), "%s.desktop", desktop_id);

    desktop_app_t *apps = NULL;
    int n = collect_desktop_apps(true, NULL, &apps);
    desktop_app_t found;
    bool has_found = false;
    for (int i = 0; i < n; i++) {
        if (strcmp(apps[i].id, desktop_id) == 0 || strcmp(apps[i].id, with_ext) == 0) {
            found = apps[i];
            has_found = true;
            break;
        }
    }
    free(apps);
    if (!has_found) {
        if (err_out) snprintf(err_out, err_sz, "desktop app not found");
        return -1;
    }

    char tok_buf[1024];
    char *argv[64];
    if (!tokenize_desktop_exec(found.exec_cmd, tok_buf, sizeof(tok_buf), argv, 64)) {
        if (err_out) snprintf(err_out, err_sz, "invalid Exec in desktop file");
        return -1;
    }

    launch_opts_t merged = *req_opts;
    if (found.terminal) merged.terminal = true;
    if (!merged.cwd[0] && found.work_dir[0]) {
        snprintf(merged.cwd, sizeof(merged.cwd), "%s", found.work_dir);
    }

    return spawn_detached_in_linux_compositor(ctx, argv, &merged, used_env, err_out, err_sz);
}

/* =========================================================================
 * Device Info & Storage Info
 * ========================================================================= */
static void append_device_info_fields(sbuf_t *sb) {
    struct utsname uts;
    memset(&uts, 0, sizeof(uts));
    uname(&uts);

    struct sysinfo si;
    memset(&si, 0, sizeof(si));
    sysinfo(&si);

    long cores = sysconf(_SC_NPROCESSORS_ONLN);
    if (cores < 1) cores = 1;

    uint64_t ram_total = (uint64_t)si.totalram * (uint64_t)si.mem_unit;
    uint64_t ram_avail = (uint64_t)si.freeram * (uint64_t)si.mem_unit;
    FILE *mf = fopen("/proc/meminfo", "r");
    if (mf) {
        char line[256];
        while (fgets(line, sizeof(line), mf)) {
            unsigned long long kb = 0;
            if (sscanf(line, "MemTotal: %llu kB", &kb) == 1) ram_total = kb * 1024ULL;
            else if (sscanf(line, "MemAvailable: %llu kB", &kb) == 1) ram_avail = kb * 1024ULL;
        }
        fclose(mf);
    }

    char cpu_model[128] = {0};
    if (!bridge_read_file_str("/proc/device-tree/model", cpu_model, sizeof(cpu_model)) || !cpu_model[0]) {
        snprintf(cpu_model, sizeof(cpu_model), "%s", uts.machine);
    }

    sbuf_append(sb, "\"hostname\":");
    sbuf_append_json_str(sb, uts.nodename);
    sbuf_append(sb, ",\"kernel\":");
    sbuf_append_json_str(sb, uts.release);
    sbuf_append(sb, ",\"arch\":");
    sbuf_append_json_str(sb, uts.machine);
    sbuf_append(sb, ",\"cpuModel\":");
    sbuf_append_json_str(sb, cpu_model);
    sbuf_printf(sb, ",\"cpuCores\":%ld,\"ramTotalBytes\":%llu,\"ramAvailableBytes\":%llu,\"uptimeSec\":%ld",
                cores, (unsigned long long)ram_total, (unsigned long long)ram_avail, (long)si.uptime);
}

void bridge_sys_on_client_disconnect(bridge_ctx_t *ctx, uint64_t client_id) {
    if (!ctx || client_id == 0) return;
    bool revert = false;
    pthread_mutex_lock(&ctx->fold_lock);
    if (ctx->display_control_owner == client_id) {
        ctx->display_control_owner = 0;
        snprintf(ctx->fold.display_control, sizeof(ctx->fold.display_control), "local");
        revert = true;
    }
    pthread_mutex_unlock(&ctx->fold_lock);
    if (revert) {
        fprintf(stderr, "[robot-linux-bridge] display_control owner client %llu disconnected -> reverting to local\n",
                (unsigned long long)client_id);
        bridge_wm_send_json(ctx, "{\"cmd\":\"set_display_control\",\"mode\":\"local\"}");
    }
}

/* =========================================================================
 * sys.sock Command Dispatcher
 * ========================================================================= */
void bridge_sys_handle(bridge_ctx_t *ctx, bridge_client_t *c, int64_t id,
                       const char *cmd, const char *req_json) {
    if (strcmp(cmd, "ping") == 0) {
        bridge_client_send_ok(c, id, "\"pong\":true,\"version\":\"" BRIDGE_VERSION "\"");
        return;
    }

    if (strcmp(cmd, "subscribe") == 0) {
        const char *topics = json_obj_find_val(req_json, "topics");
        if (topics && *topics == '[') {
            uint32_t mask = 0;
            if (json_array_contains(topics, "sys"))     mask |= TOPIC_SYS;
            if (json_array_contains(topics, "fold"))    mask |= TOPIC_FOLD;
            if (json_array_contains(topics, "dpms"))    mask |= TOPIC_DPMS;
            if (json_array_contains(topics, "display")) mask |= (TOPIC_DPMS | TOPIC_FOLD);
            if (json_array_contains(topics, "hw_key"))  mask |= TOPIC_HW_KEY;
            if (json_array_contains(topics, "pkg"))     mask |= TOPIC_PKG;
            c->topics = mask;
        } else {
            c->topics |= (TOPIC_SYS | TOPIC_FOLD | TOPIC_DPMS | TOPIC_HW_KEY | TOPIC_PKG);
        }
        bridge_client_send_ok(c, id, NULL);

        bridge_fold_state_t snap;
        bridge_fold_get_snapshot(ctx, &snap);
        if (c->topics & TOPIC_FOLD) {
            char *fev = bridge_fold_event_json(&snap, true, 0);
            bridge_client_send_line(c, fev);
            free(fev);
        }
        if (c->topics & TOPIC_DPMS) {
            char *dev = bridge_dpms_event_json(&snap, "snapshot");
            bridge_client_send_line(c, dev);
            free(dev);
        }
        return;
    }

    if (strcmp(cmd, "locale_get") == 0) {
        char *j = bridge_sys_locale_json(ctx);
        if (j && j[0] == '{' && strlen(j) >= 2) {
            j[strlen(j) - 1] = '\0';
            bridge_client_send_ok(c, id, j + 1);
        } else {
            bridge_client_send_err(c, id, "locale query failed");
        }
        free(j);
        return;
    }

    if (strcmp(cmd, "locale_set") == 0) {
        char tag[64] = {0};
        if (!json_get_string(req_json, "languageTag", tag, sizeof(tag)) &&
            !json_get_string(req_json, "lang", tag, sizeof(tag))) {
            bridge_client_send_err(c, id, "missing languageTag");
            return;
        }
        if (sys_locale_set(ctx, tag)) {
            bridge_polkit_notify_locale_changed(ctx);
            bridge_client_send_ok(c, id, NULL);
        } else {
            bridge_client_send_err(c, id, "failed to set locale");
        }
        return;
    }

    if (strcmp(cmd, "time_get") == 0) {
        char *j = bridge_sys_time_json(ctx);
        if (j && j[0] == '{' && strlen(j) >= 2) {
            j[strlen(j) - 1] = '\0';
            bridge_client_send_ok(c, id, j + 1);
        } else {
            bridge_client_send_err(c, id, "time query failed");
        }
        free(j);
        return;
    }

    if (strcmp(cmd, "time_set_timezone") == 0) {
        char tz[128] = {0};
        if (!json_get_string(req_json, "timezone", tz, sizeof(tz))) {
            bridge_client_send_err(c, id, "missing timezone");
            return;
        }
        if (sys_time_set_tz(ctx, tz)) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "failed to set timezone");
        return;
    }

    if (strcmp(cmd, "time_set_ntp") == 0) {
        bool en = false;
        if (!json_get_bool(req_json, "enabled", &en)) {
            bridge_client_send_err(c, id, "missing enabled");
            return;
        }
        if (sys_time_set_ntp(ctx, en)) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "failed to set ntp");
        return;
    }

    if (strcmp(cmd, "time_set_epoch_ms") == 0) {
        int64_t ms = 0;
        if (!json_get_int64(req_json, "epochMillis", &ms)) {
            bridge_client_send_err(c, id, "missing epochMillis");
            return;
        }
        if (sys_time_set_epoch_ms(ctx, ms)) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "failed to set time");
        return;
    }

    if (strcmp(cmd, "hostname_get") == 0) {
        char *j = bridge_sys_hostname_json(ctx);
        if (j && j[0] == '{' && strlen(j) >= 2) {
            j[strlen(j) - 1] = '\0';
            bridge_client_send_ok(c, id, j + 1);
        } else {
            bridge_client_send_err(c, id, "hostname query failed");
        }
        free(j);
        return;
    }

    if (strcmp(cmd, "hostname_set") == 0) {
        char host[128] = {0};
        if (!json_get_string(req_json, "hostname", host, sizeof(host))) {
            bridge_client_send_err(c, id, "missing hostname");
            return;
        }
        if (sys_hostname_set(ctx, host)) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "failed to set hostname");
        return;
    }

    if (strcmp(cmd, "theme_get") == 0) {
        bool dark = sys_theme_get_dark();
        bridge_client_send_ok(c, id, dark ? "\"dark\":true" : "\"dark\":false");
        return;
    }

    if (strcmp(cmd, "theme_set_dark") == 0) {
        bool dark = false;
        if (!json_get_bool(req_json, "dark", &dark)) {
            bridge_client_send_err(c, id, "missing dark");
            return;
        }
        if (sys_theme_set_dark(dark)) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "failed to write theme config");
        return;
    }

    if (strcmp(cmd, "fold_config_get") == 0) {
        sbuf_t sb;
        sbuf_init(&sb, 192);
        read_fold_config_fields(&sb);
        bridge_client_send_ok(c, id, sb.data);
        sbuf_free(&sb);
        return;
    }

    if (strcmp(cmd, "fold_config_set") == 0) {
        if (write_fold_config(req_json)) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "failed to write /etc/blanc-fold.conf");
        return;
    }

    if (strcmp(cmd, "display_brightness_get") == 0) {
        const char *resolved = "inner";
        int did = parse_display_target_json(ctx, req_json, true, true, &resolved);
        if (did < 0) {
            bridge_client_send_err(c, id, "invalid display");
            return;
        }
        int target_id = (did == BRIDGE_DISPLAY_ALL) ? BRIDGE_DISPLAY_INNER : did;
        if (did == BRIDGE_DISPLAY_ALL) resolved = "inner";
        char dir[256], bp[320], mp[320];
        if (!resolve_backlight_dir(target_id, dir, sizeof(dir))) {
            bridge_client_send_err(c, id, "no backlight device");
            return;
        }
        snprintf(bp, sizeof(bp), "%s/brightness", dir);
        snprintf(mp, sizeof(mp), "%s/max_brightness", dir);
        long long raw = 0, max_v = 0;
        if (!bridge_read_file_ll(bp, &raw) || !bridge_read_file_ll(mp, &max_v) || max_v <= 0) {
            bridge_client_send_err(c, id, "failed to read backlight");
            return;
        }
        double norm = (double)raw / (double)max_v;
        if (norm < 0.0) norm = 0.0;
        if (norm > 1.0) norm = 1.0;
        sbuf_t sb;
        sbuf_init(&sb, 192);
        sbuf_printf(&sb, "\"displayId\":%d,\"display\":\"%s\",\"brightness\":%.4f,\"raw\":%lld,\"max\":%lld",
                    target_id, resolved, norm, raw, max_v);
        bridge_client_send_ok(c, id, sb.data);
        sbuf_free(&sb);
        return;
    }

    if (strcmp(cmd, "display_brightness_set") == 0) {
        const char *resolved = "inner";
        int did = parse_display_target_json(ctx, req_json, true, true, &resolved);
        if (did < 0) {
            bridge_client_send_err(c, id, "invalid display");
            return;
        }
        int raw_i = -1;
        double norm = -1.0;
        bool has_raw = json_get_int(req_json, "raw", &raw_i);
        bool has_norm = json_get_double(req_json, "brightness", &norm);
        if (!has_raw && !has_norm) {
            bridge_client_send_err(c, id, "missing brightness or raw");
            return;
        }
        if (has_norm) {
            if (norm < 0.0) norm = 0.0;
            if (norm > 1.0) norm = 1.0;
        }
        if (has_raw && raw_i < 0) raw_i = 0;

        /* Forward to robot-wm FIRST so pending_fold_reveal & OFF/DOZE backlight deferral stays atomic;
         * fall back to direct sysfs write ONLY when robot-wm is unreachable. */
        bool ok = false;
        if (did == BRIDGE_DISPLAY_ALL) {
            char wm1[128], wm2[128];
            if (has_raw) {
                snprintf(wm1, sizeof(wm1), "{\"cmd\":\"display_brightness\",\"display\":\"inner\",\"raw\":%d}", raw_i);
                snprintf(wm2, sizeof(wm2), "{\"cmd\":\"display_brightness\",\"display\":\"outer\",\"raw\":%d}", raw_i);
            } else {
                snprintf(wm1, sizeof(wm1), "{\"cmd\":\"display_brightness\",\"display\":\"inner\",\"brightness\":%.6f}", norm);
                snprintf(wm2, sizeof(wm2), "{\"cmd\":\"display_brightness\",\"display\":\"outer\",\"brightness\":%.6f}", norm);
            }
            bool wm_ok = bridge_wm_send_json(ctx, wm1);
            wm_ok = bridge_wm_send_json(ctx, wm2) || wm_ok;
            if (wm_ok) {
                ok = true;
            } else {
                bool o1 = has_raw ? set_one_backlight_raw(BL_INNER_DIR, raw_i) : set_one_backlight_norm(BL_INNER_DIR, norm);
                bool o2 = has_raw ? set_one_backlight_raw(BL_OUTER_DIR, raw_i) : set_one_backlight_norm(BL_OUTER_DIR, norm);
                ok = o1 || o2;
            }
        } else {
            char wm_cmd[128];
            if (has_raw) {
                snprintf(wm_cmd, sizeof(wm_cmd),
                         "{\"cmd\":\"display_brightness\",\"display\":\"%s\",\"raw\":%d}",
                         resolved, raw_i);
            } else {
                snprintf(wm_cmd, sizeof(wm_cmd),
                         "{\"cmd\":\"display_brightness\",\"display\":\"%s\",\"brightness\":%.6f}",
                         resolved, norm);
            }
            if (bridge_wm_send_json(ctx, wm_cmd)) {
                ok = true;
            } else {
                char dir[256];
                if (resolve_backlight_dir(did, dir, sizeof(dir))) {
                    ok = has_raw ? set_one_backlight_raw(dir, raw_i) : set_one_backlight_norm(dir, norm);
                }
            }
        }
        if (ok) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "failed to write backlight");
        return;
    }

    if (strcmp(cmd, "display_control_set") == 0) {
        char mode[16] = {0};
        if (!json_get_string(req_json, "mode", mode, sizeof(mode)) ||
            (strcmp(mode, "android") != 0 && strcmp(mode, "local") != 0)) {
            bridge_client_send_err(c, id, "mode must be android|local");
            return;
        }
        char wm_cmd[96];
        snprintf(wm_cmd, sizeof(wm_cmd), "{\"cmd\":\"set_display_control\",\"mode\":\"%s\"}", mode);
        bool sent = (strcmp(mode, "android") == 0)
            ? bridge_wm_send_json_persistent(ctx, wm_cmd)
            : bridge_wm_send_json(ctx, wm_cmd);
        if (!sent) {
            bridge_client_send_err(c, id, "robot-wm unreachable");
            return;
        }
        pthread_mutex_lock(&ctx->fold_lock);
        snprintf(ctx->fold.display_control, sizeof(ctx->fold.display_control), "%s", mode);
        ctx->display_control_owner = (strcmp(mode, "android") == 0) ? c->client_id : 0;
        pthread_mutex_unlock(&ctx->fold_lock);

        char extra[64];
        snprintf(extra, sizeof(extra), "\"mode\":\"%s\"", mode);
        bridge_client_send_ok(c, id, extra);
        return;
    }

    if (strcmp(cmd, "display_power_set") == 0) {
        const char *resolved = NULL;
        int did = parse_display_target_json(ctx, req_json, false, false, &resolved);
        if (did != BRIDGE_DISPLAY_INNER && did != BRIDGE_DISPLAY_OUTER) {
            bridge_client_send_err(c, id, "display must be 0|1|inner|outer|DSI-2|DSI-1");
            return;
        }
        char mode[16] = {0};
        if (!json_get_string(req_json, "mode", mode, sizeof(mode)) ||
            (strcmp(mode, "on") != 0 && strcmp(mode, "doze") != 0 && strcmp(mode, "off") != 0)) {
            bridge_client_send_err(c, id, "mode must be on|doze|off");
            return;
        }
        char wm_cmd[128];
        snprintf(wm_cmd, sizeof(wm_cmd),
                 "{\"cmd\":\"display_power\",\"display\":\"%s\",\"mode\":\"%s\"}",
                 resolved, mode);
        if (!bridge_wm_send_json(ctx, wm_cmd)) {
            bridge_client_send_err(c, id, "robot-wm unreachable");
            return;
        }
        char extra[128];
        snprintf(extra, sizeof(extra),
                 "\"displayId\":%d,\"display\":\"%s\",\"output\":\"%s\",\"mode\":\"%s\"",
                 did, resolved, (did == BRIDGE_DISPLAY_OUTER) ? "DSI-1" : "DSI-2", mode);
        bridge_client_send_ok(c, id, extra);
        return;
    }

    if (strcmp(cmd, "display_state_get") == 0) {
        bridge_fold_state_t snap;
        bridge_fold_get_snapshot(ctx, &snap);
        char *fields = bridge_display_state_fields_json(&snap);
        bridge_client_send_ok(c, id, fields);
        free(fields);
        return;
    }

    if (strcmp(cmd, "display_dpms_set") == 0) {
        char mode[16] = {0};
        if (!json_get_string(req_json, "mode", mode, sizeof(mode)) ||
            (strcmp(mode, "on") != 0 && strcmp(mode, "off") != 0 && strcmp(mode, "doze") != 0)) {
            bridge_client_send_err(c, id, "mode must be on|off|doze");
            return;
        }
        char wm_cmd[96];
        snprintf(wm_cmd, sizeof(wm_cmd), "{\"cmd\":\"dpms\",\"mode\":\"%s\"}", mode);
        if (bridge_wm_send_json(ctx, wm_cmd)) {
            char extra[64];
            snprintf(extra, sizeof(extra), "\"mode\":\"%s\"", mode);
            bridge_client_send_ok(c, id, extra);
        } else {
            bridge_client_send_err(c, id, "robot-wm unreachable");
        }
        return;
    }

    if (strcmp(cmd, "power_key_mode_set") == 0) {
        char mode[16] = {0};
        if (!json_get_string(req_json, "mode", mode, sizeof(mode)) ||
            (strcmp(mode, "bridge") != 0 && strcmp(mode, "local") != 0)) {
            bridge_client_send_err(c, id, "mode must be bridge|local");
            return;
        }
        char wm_cmd[96];
        snprintf(wm_cmd, sizeof(wm_cmd), "{\"cmd\":\"set_power_key_mode\",\"mode\":\"%s\"}", mode);
        if (bridge_wm_send_json(ctx, wm_cmd)) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "robot-wm unreachable");
        return;
    }

    if (strcmp(cmd, "fold_override_set") == 0) {
        char mode[16] = {0};
        if (!json_get_string(req_json, "mode", mode, sizeof(mode)) ||
            (strcmp(mode, "auto") != 0 && strcmp(mode, "outer") != 0 && strcmp(mode, "inner") != 0)) {
            bridge_client_send_err(c, id, "mode must be auto|outer|inner");
            return;
        }
        char wm_cmd[96];
        snprintf(wm_cmd, sizeof(wm_cmd), "{\"cmd\":\"set_fold_override\",\"mode\":\"%s\"}", mode);
        if (bridge_wm_send_json(ctx, wm_cmd)) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "robot-wm unreachable");
        return;
    }

    if (strcmp(cmd, "focus_android") == 0) {
        if (bridge_wm_send_json(ctx, "{\"cmd\":\"focus_android\"}")) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "robot-wm unreachable");
        return;
    }

    if (strcmp(cmd, "fold_state_get") == 0) {
        bridge_fold_state_t snap;
        bridge_fold_get_snapshot(ctx, &snap);
        char *rep = bridge_fold_event_json(&snap, false, id);
        bridge_client_send_line(c, rep);
        free(rep);
        return;
    }

    if (strcmp(cmd, "flashlight_get") == 0) {
        bool en = bridge_sys_flashlight_get();
        bridge_client_send_ok(c, id, en ? "\"enabled\":true" : "\"enabled\":false");
        return;
    }

    if (strcmp(cmd, "flashlight_set") == 0) {
        bool en = false;
        double intensity = 0.8;
        if (!json_get_bool(req_json, "enabled", &en)) {
            bridge_client_send_err(c, id, "missing enabled");
            return;
        }
        json_get_double(req_json, "intensity", &intensity);
        if (bridge_sys_flashlight_set(en, (float)intensity)) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "failed to toggle flashlight LEDs");
        return;
    }

    if (strcmp(cmd, "power_reboot") == 0) {
        if (logind_power_call(ctx, "Reboot")) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "logind Reboot denied");
        return;
    }
    if (strcmp(cmd, "power_off") == 0) {
        if (logind_power_call(ctx, "PowerOff")) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "logind PowerOff denied");
        return;
    }
    if (strcmp(cmd, "power_suspend") == 0) {
        if (logind_power_call(ctx, "Suspend")) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "logind Suspend denied");
        return;
    }

    if (strcmp(cmd, "device_info") == 0) {
        sbuf_t sb;
        sbuf_init(&sb, 384);
        append_device_info_fields(&sb);
        bridge_client_send_ok(c, id, sb.data);
        sbuf_free(&sb);
        return;
    }

    if (strcmp(cmd, "storage_info") == 0) {
        char path[256] = "/";
        json_get_string(req_json, "path", path, sizeof(path));
        if (!path[0]) snprintf(path, sizeof(path), "/");
        struct statvfs st;
        memset(&st, 0, sizeof(st));
        uint64_t total = 0, free_b = 0, avail = 0, used = 0;
        if (statvfs(path, &st) == 0) {
            total = (uint64_t)st.f_blocks * (uint64_t)st.f_frsize;
            free_b = (uint64_t)st.f_bfree * (uint64_t)st.f_frsize;
            avail = (uint64_t)st.f_bavail * (uint64_t)st.f_frsize;
            used = total >= free_b ? (total - free_b) : 0;
        }
        sbuf_t sb;
        sbuf_init(&sb, 256);
        sbuf_append(&sb, "\"path\":");
        sbuf_append_json_str(&sb, path);
        sbuf_printf(&sb, ",\"totalBytes\":%llu,\"freeBytes\":%llu,\"availableBytes\":%llu,\"usedBytes\":%llu",
                    (unsigned long long)total, (unsigned long long)free_b,
                    (unsigned long long)avail, (unsigned long long)used);
        bridge_client_send_ok(c, id, sb.data);
        sbuf_free(&sb);
        return;
    }

    if (strcmp(cmd, "apps_list") == 0) {
        bool inc_term = false;
        int offset = 0, limit = 0, max_bytes_i = 0;
        char loc_override[64] = {0};
        json_get_bool(req_json, "includeTerminal", &inc_term);
        json_get_int(req_json, "offset", &offset);
        json_get_int(req_json, "limit", &limit);
        json_get_int(req_json, "maxBytes", &max_bytes_i);
        json_get_string(req_json, "locale", loc_override, sizeof(loc_override));
        if (offset < 0) offset = 0;
        if (limit < 0) limit = 0;

        size_t max_bytes = BRIDGE_MAX_LINE - 2048;
        if (max_bytes_i >= 4096 && (size_t)max_bytes_i < max_bytes) {
            max_bytes = (size_t)max_bytes_i;
        }

        desktop_app_t *apps = NULL;
        int n = collect_desktop_apps(inc_term, loc_override[0] ? loc_override : NULL, &apps);

        sbuf_t arr;
        sbuf_init(&arr, 4096);
        int sent = 0;
        bool has_more = false;
        for (int i = offset; i < n; i++) {
            if (limit > 0 && sent >= limit) {
                has_more = true;
                break;
            }
            sbuf_t entry;
            sbuf_init(&entry, 384);
            if (sent > 0) sbuf_append_char(&entry, ',');
            sbuf_append(&entry, "{\"id\":");
            sbuf_append_json_str(&entry, apps[i].id);
            sbuf_append(&entry, ",\"name\":");
            sbuf_append_json_str(&entry, apps[i].name);
            sbuf_append(&entry, ",\"comment\":");
            sbuf_append_json_str(&entry, apps[i].comment);
            sbuf_append(&entry, ",\"icon\":");
            sbuf_append_json_str(&entry, apps[i].icon);
            sbuf_append(&entry, ",\"categories\":");
            sbuf_append_json_str(&entry, apps[i].categories);
            sbuf_append(&entry, ",\"startupWmClass\":");
            sbuf_append_json_str(&entry, apps[i].startup_wm_class);
            sbuf_printf(&entry, ",\"terminal\":%s,\"exec\":", apps[i].terminal ? "true" : "false");
            sbuf_append_json_str(&entry, apps[i].exec_cmd);
            sbuf_append_char(&entry, '}');

            if (sent > 0 && arr.len + entry.len + 128 > max_bytes) {
                sbuf_free(&entry);
                has_more = true;
                break;
            }
            sbuf_append_n(&arr, entry.data, entry.len);
            sbuf_free(&entry);
            sent++;
        }
        free(apps);

        sbuf_t sb;
        sbuf_init(&sb, arr.len + 128);
        sbuf_printf(&sb, "\"total\":%d,\"offset\":%d,\"hasMore\":%s,\"apps\":[",
                    n, offset, has_more ? "true" : "false");
        sbuf_append_n(&sb, arr.data, arr.len);
        sbuf_append_char(&sb, ']');
        sbuf_free(&arr);
        bridge_client_send_ok(c, id, sb.data);
        sbuf_free(&sb);
        return;
    }

    if (strcmp(cmd, "app_icon") == 0) {
        char icon_name[256] = {0};
        char app_id[128] = {0};
        int size = 128;
        json_get_string(req_json, "icon", icon_name, sizeof(icon_name));
        if (!json_get_string(req_json, "appId", app_id, sizeof(app_id))) {
            if (!json_get_string(req_json, "desktopId", app_id, sizeof(app_id))) {
                json_get_string_any_occ(req_json, "id", app_id, sizeof(app_id));
            }
        }
        json_get_int(req_json, "size", &size);
        if (size < 16) size = 16;
        if (size > 512) size = 512;

        if (!icon_name[0] && app_id[0]) {
            lookup_icon_name_for_app_id(app_id, icon_name, sizeof(icon_name));
        }
        if (!icon_name[0]) {
            bridge_client_send_err(c, id, "missing icon or appId");
            return;
        }

        char resolved[512] = {0};
        if (!resolve_icon_path(icon_name, size, resolved, sizeof(resolved))) {
            bridge_client_send_err(c, id, "icon not found");
            return;
        }

        uint8_t *raw = NULL;
        size_t raw_len = 0;
        const char *fmt = "png";
        const char *mime = "image/png";
        int img_w = 0, img_h = 0;

        bool is_svg = has_suffix_ci(resolved, ".svg") || has_suffix_ci(resolved, ".svgz");
        if (is_svg) {
            if (rasterize_svg_to_png(resolved, size, &raw, &raw_len)) {
                parse_png_dimensions(raw, raw_len, &img_w, &img_h);
                fmt = "png";
                mime = "image/png";
            } else if (read_binary_file_capped(resolved, ICON_MAX_RAW_BYTES, &raw, &raw_len)) {
                fmt = "svg";
                mime = "image/svg+xml";
            } else {
                bridge_client_send_err(c, id, "failed to read svg icon");
                return;
            }
        } else {
            if (!read_binary_file_capped(resolved, ICON_MAX_RAW_BYTES, &raw, &raw_len)) {
                bridge_client_send_err(c, id, "icon file unreadable or too large");
                return;
            }
            if (parse_png_dimensions(raw, raw_len, &img_w, &img_h)) {
                fmt = "png";
                mime = "image/png";
            } else if (has_suffix_ci(resolved, ".jpg") || has_suffix_ci(resolved, ".jpeg")) {
                fmt = "jpeg";
                mime = "image/jpeg";
            } else if (has_suffix_ci(resolved, ".webp")) {
                fmt = "webp";
                mime = "image/webp";
            } else if (raw_len >= 4 && (memcmp(raw, "<svg", 4) == 0 || memcmp(raw, "<?xm", 4) == 0)) {
                fmt = "svg";
                mime = "image/svg+xml";
            } else {
                free(raw);
                bridge_client_send_err(c, id, "unsupported icon format");
                return;
            }
        }

        sbuf_t sb;
        sbuf_init(&sb, ((raw_len + 2) / 3) * 4 + 256);
        sbuf_printf(&sb, "\"format\":\"%s\",\"mimeType\":\"%s\",\"width\":%d,\"height\":%d,\"path\":",
                    fmt, mime, img_w, img_h);
        sbuf_append_json_str(&sb, resolved);
        sbuf_append(&sb, ",\"data\":\"");
        sbuf_append_base64(&sb, raw, raw_len);
        sbuf_append_char(&sb, '"');
        free(raw);
        bridge_client_send_ok(c, id, sb.data);
        sbuf_free(&sb);
        return;
    }

    if (strcmp(cmd, "apps_launch") == 0) {
        char app_id[128] = {0};
        if (!json_get_string(req_json, "appId", app_id, sizeof(app_id))) {
            if (!json_get_string(req_json, "desktopId", app_id, sizeof(app_id))) {
                json_get_string_any_occ(req_json, "id", app_id, sizeof(app_id));
            }
        }
        if (!app_id[0]) {
            bridge_client_send_err(c, id, "missing appId");
            return;
        }
        launch_opts_t opts;
        parse_launch_opts(req_json, &opts);
        linux_comp_env_t used_env;
        memset(&used_env, 0, sizeof(used_env));
        char err_buf[128] = {0};
        pid_t pid = launch_desktop_app_by_id(ctx, app_id, &opts, &used_env, err_buf, sizeof(err_buf));
        bool allow_xwayland = opts.allow_xwayland;
        launch_opts_free(&opts);

        if (pid > 0) {
            sbuf_t sb;
            sbuf_init(&sb, 192);
            sbuf_printf(&sb, "\"pid\":%ld,\"waylandDisplay\":", (long)pid);
            sbuf_append_json_str(&sb, used_env.wayland_display);
            sbuf_append(&sb, ",\"x11Display\":");
            sbuf_append_json_str(&sb, allow_xwayland ? used_env.x11_display : "");
            sbuf_printf(&sb, ",\"allowXwayland\":%s", allow_xwayland ? "true" : "false");
            bridge_client_send_ok(c, id, sb.data);
            sbuf_free(&sb);
        } else {
            bridge_client_send_err(c, id, err_buf[0] ? err_buf : "failed to launch desktop app");
        }
        return;
    }

    if (strcmp(cmd, "apps_launch_cmd") == 0) {
        launch_opts_t opts;
        parse_launch_opts(req_json, &opts);

        char **argv_alloc = NULL;
        int argv_n = 0;
        char tok_buf[1024];
        char *argv_stack[64];
        char *const *launch_argv = NULL;

        const char *argv_v = json_obj_find_val(req_json, "argv");
        if (argv_v && *argv_v == '[') {
            argv_n = json_parse_string_array(argv_v, &argv_alloc, 60);
            if (argv_n > 0) {
                for (int i = 0; i < argv_n; i++) argv_stack[i] = argv_alloc[i];
                argv_stack[argv_n] = NULL;
                launch_argv = argv_stack;
            }
        }
        if (!launch_argv) {
            char cmd_str[512] = {0};
            if (json_get_string(req_json, "command", cmd_str, sizeof(cmd_str)) && cmd_str[0]) {
                if (tokenize_desktop_exec(cmd_str, tok_buf, sizeof(tok_buf), argv_stack, 64)) {
                    launch_argv = argv_stack;
                }
            }
        }

        if (!launch_argv) {
            for (int i = 0; i < argv_n; i++) free(argv_alloc[i]);
            free(argv_alloc);
            launch_opts_free(&opts);
            bridge_client_send_err(c, id, "missing command or argv");
            return;
        }

        linux_comp_env_t used_env;
        memset(&used_env, 0, sizeof(used_env));
        char err_buf[128] = {0};
        pid_t pid = spawn_detached_in_linux_compositor(ctx, launch_argv, &opts, &used_env,
                                                       err_buf, sizeof(err_buf));
        bool allow_xwayland = opts.allow_xwayland;

        for (int i = 0; i < argv_n; i++) free(argv_alloc[i]);
        free(argv_alloc);
        launch_opts_free(&opts);

        if (pid > 0) {
            sbuf_t sb;
            sbuf_init(&sb, 192);
            sbuf_printf(&sb, "\"pid\":%ld,\"waylandDisplay\":", (long)pid);
            sbuf_append_json_str(&sb, used_env.wayland_display);
            sbuf_append(&sb, ",\"x11Display\":");
            sbuf_append_json_str(&sb, allow_xwayland ? used_env.x11_display : "");
            sbuf_printf(&sb, ",\"allowXwayland\":%s", allow_xwayland ? "true" : "false");
            bridge_client_send_ok(c, id, sb.data);
            sbuf_free(&sb);
        } else {
            bridge_client_send_err(c, id, err_buf[0] ? err_buf : "failed to launch command");
        }
        return;
    }

    if (strcmp(cmd, "linux_wm_status") == 0) {
        linux_comp_env_t cenv;
        read_linux_compositor_env(ctx, &cenv);
        bool running = is_linux_compositor_running(&cenv);

        sbuf_t sb;
        sbuf_init(&sb, 256);
        sbuf_printf(&sb, "\"running\":%s,\"waylandDisplay\":", running ? "true" : "false");
        sbuf_append_json_str(&sb, running ? cenv.wayland_display : "");
        sbuf_append(&sb, ",\"x11Display\":");
        sbuf_append_json_str(&sb, running ? cenv.x11_display : "");
        sbuf_append(&sb, ",\"socketPath\":");
        sbuf_append_json_str(&sb, cenv.socket_path);
        bridge_client_send_ok(c, id, sb.data);
        sbuf_free(&sb);
        return;
    }

    if (strcmp(cmd, "open_uri") == 0) {
        char uri[1024] = {0};
        if (!json_get_string(req_json, "uri", uri, sizeof(uri)) || !uri[0]) {
            bridge_client_send_err(c, id, "missing uri");
            return;
        }
        bool allowed = (strncmp(uri, "http://", 7) == 0 ||
                        strncmp(uri, "https://", 8) == 0 ||
                        strncmp(uri, "mailto:", 7) == 0 ||
                        strncmp(uri, "tel:", 4) == 0 ||
                        strncmp(uri, "file://", 7) == 0);
        if (!allowed) {
            bridge_client_send_err(c, id, "unsupported uri scheme");
            return;
        }
        char *argv[] = { "xdg-open", uri, NULL };
        launch_opts_t opts;
        memset(&opts, 0, sizeof(opts));
        opts.allow_xwayland = true;
        char err_buf[128] = {0};
        if (spawn_detached_in_linux_compositor(ctx, argv, &opts, NULL, err_buf, sizeof(err_buf)) > 0) {
            bridge_client_send_ok(c, id, NULL);
        } else {
            bridge_client_send_err(c, id, err_buf[0] ? err_buf : "xdg-open failed");
        }
        return;
    }

    if (strncmp(cmd, "svc_", 4) == 0 && bridge_systemd_handle(ctx, c, id, cmd, req_json)) {
        return;
    }

    if (strncmp(cmd, "pkg_", 4) == 0 && bridge_pkg_handle(ctx, c, id, cmd, req_json)) {
        return;
    }

    bridge_client_send_err(c, id, "unknown sys command");
}
