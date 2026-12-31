#include "bridge.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <systemd/sd-login.h>
#include <time.h>
#include <unistd.h>

#define POLKIT_SVC            "org.freedesktop.PolicyKit1"
#define POLKIT_AUTH_PATH      "/org/freedesktop/PolicyKit1/Authority"
#define POLKIT_AUTH_IF        "org.freedesktop.PolicyKit1.Authority"
#define POLKIT_AGENT_IF       "org.freedesktop.PolicyKit1.AuthenticationAgent"
#define POLKIT_AGENT_OBJ_PATH "/org/linux/PolkitAgent"
#define POLKIT_ERR_CANCELLED  "org.freedesktop.PolicyKit1.Error.Cancelled"
#define POLKIT_ERR_FAILED     "org.freedesktop.PolicyKit1.Error.Failed"

#define POLKIT_HELPER_SOCK    "/run/polkit/agent-helper.socket"
#define POLKIT_HELPER_BIN     "/usr/lib/polkit-1/polkit-agent-helper-1"

#define FP_SVC                "net.reactivated.Fprint"
#define FP_MGR_PATH           "/net/reactivated/Fprint/Manager"
#define FP_MGR_IF             "net.reactivated.Fprint.Manager"
#define FP_DEV_IF             "net.reactivated.Fprint.Device"

#define POLKIT_MAX_DETAILS    24
#define POLKIT_MAX_IDENTITIES 16

typedef struct polkit_kv {
    char key[128];
    char val[512];
} polkit_kv_t;

typedef struct polkit_identity {
    char kind[32];        /* "unix-user" | "unix-group" */
    uint32_t uid;
    char username[64];
    char display_name[128];
    bool has_fingerprint;
} polkit_identity_t;

typedef struct polkit_req {
    uint64_t request_id;
    sd_bus_message *dbus_msg; /* Non-NULL if handled directly on polkit_bus */
    uint64_t relay_client_id; /* Non-zero if forwarded from --polkit-session-relay */
    int64_t relay_req_id;

    char action_id[256];
    char message[1024];
    char icon_name[128];
    char cookie[512];

    char process_name[128];
    int process_pid;
    char command_line[512];

    polkit_kv_t details[POLKIT_MAX_DETAILS];
    int detail_count;

    polkit_identity_t identities[POLKIT_MAX_IDENTITIES];
    int identity_count;
    int selected_idx;

    bool fp_available;
    char fp_state[32];    /* scanning|no_match|retry|timeout|failed|unavailable|matched */
    char fp_message[256];
    bool fp_can_retry;

    int primary_fd;
    pid_t primary_child_pid;
    bool primary_holding_fp;
    bool primary_waiting_pw;
    uint64_t primary_gen;

    bool pw_in_progress;

    bool resolved;
    bool authorized;
    char auth_method[16]; /* "fingerprint" | "password" */
    char cancel_reason[32];
    bool reply_sent;

    struct polkit_req *next;
} polkit_req_t;

struct bridge_polkit_mgr {
    bridge_ctx_t *ctx;
    pthread_mutex_t lock;
    pthread_t thread;
    bool running;
    int wake_fd;

    sd_bus *bus;
    sd_bus_slot *vtable_slot;
    sd_bus_slot *name_owner_slot;
    sd_bus_slot *login_new_slot;
    sd_bus_slot *login_rem_slot;
    sd_bus_slot *login_user_slot;

    bool registered;
    char reg_session_id[64];
    char reg_locale[64];
    bool reg_fallback;
    bool reregister_needed;

    uint64_t next_request_id;
    polkit_req_t *active;
    polkit_req_t *queue_head;
    polkit_req_t *queue_tail;
    polkit_req_t *done_head;
    polkit_req_t *done_tail;
};

/* =========================================================================
 * Utility Helpers
 * ========================================================================= */
static int64_t polkit_mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static void polkit_wake(bridge_polkit_mgr_t *mgr) {
    if (!mgr || mgr->wake_fd < 0) return;
    uint64_t one = 1;
    ssize_t w = write(mgr->wake_fd, &one, sizeof(one));
    (void)w;
}

static void resolve_current_locale(char *out, size_t out_sz) {
    out[0] = '\0';
    const char *home = getenv("HOME");
    if (home && home[0]) {
        char path[256];
        snprintf(path, sizeof(path), "%s/.config/environment.d/90-robot-locale.conf", home);
        FILE *f = fopen(path, "r");
        if (f) {
            char line[256];
            while (fgets(line, sizeof(line), f)) {
                if (strncmp(line, "LANG=", 5) == 0 || strncmp(line, "LC_MESSAGES=", 12) == 0) {
                    char *eq = strchr(line, '=');
                    if (eq) {
                        char *v = eq + 1;
                        size_t l = strlen(v);
                        while (l > 0 && (v[l - 1] == '\n' || v[l - 1] == '\r' ||
                                         v[l - 1] == '"' || v[l - 1] == '\'')) {
                            v[--l] = '\0';
                        }
                        if (*v == '"' || *v == '\'') v++;
                        if (*v) {
                            snprintf(out, out_sz, "%.*s", (int)(out_sz - 1), v);
                            break;
                        }
                    }
                }
            }
            fclose(f);
        }
    }
    if (!out[0]) {
        FILE *f = fopen("/etc/locale.conf", "r");
        if (f) {
            char line[256];
            while (fgets(line, sizeof(line), f)) {
                if (strncmp(line, "LANG=", 5) == 0) {
                    char *v = line + 5;
                    size_t l = strlen(v);
                    while (l > 0 && (v[l - 1] == '\n' || v[l - 1] == '\r' ||
                                     v[l - 1] == '"' || v[l - 1] == '\'')) {
                        v[--l] = '\0';
                    }
                    if (*v == '"' || *v == '\'') v++;
                    if (*v) {
                        snprintf(out, out_sz, "%.*s", (int)(out_sz - 1), v);
                        break;
                    }
                }
            }
            fclose(f);
        }
    }
    if (!out[0]) {
        const char *env = getenv("LC_MESSAGES");
        if (!env || !env[0]) env = getenv("LANG");
        if (env && env[0]) {
            snprintf(out, out_sz, "%s", env);
        }
    }
    if (!out[0] || strcmp(out, "C") == 0 || strcmp(out, "POSIX") == 0) {
        snprintf(out, out_sz, "en_US.UTF-8");
    }
}

static bool polkit_user_has_fingerprint(bridge_ctx_t *ctx, const char *username) {
    if (!ctx || !username || !username[0]) return false;
    bool has_fp = false;
    sd_bus *bus = bridge_acquire_sys_bus(ctx);
    if (!bus) return false;

    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    char dev[256] = {0};
    if (sd_bus_call_method(bus, FP_SVC, FP_MGR_PATH, FP_MGR_IF, "GetDefaultDevice",
                           &err, &reply, "") >= 0 && reply) {
        const char *p = NULL;
        if (sd_bus_message_read(reply, "o", &p) >= 0 && p && p[0]) {
            snprintf(dev, sizeof(dev), "%s", p);
        }
    }
    sd_bus_message_unref(reply);
    reply = NULL;
    sd_bus_error_free(&err);

    if (dev[0]) {
        if (sd_bus_call_method(bus, FP_SVC, dev, FP_DEV_IF, "ListEnrolledFingers",
                               &err, &reply, "s", username) >= 0 &&
            sd_bus_message_enter_container(reply, 'a', "s") >= 0) {
            const char *f = NULL;
            if (sd_bus_message_read_basic(reply, 's', &f) > 0 && f && f[0]) {
                has_fp = true;
            }
            sd_bus_message_exit_container(reply);
        }
        sd_bus_message_unref(reply);
        sd_bus_error_free(&err);
    }

    bridge_release_sys_bus(ctx);
    return has_fp;
}

static void read_proc_info(int pid, char *comm_out, size_t comm_sz,
                           char *cmd_out, size_t cmd_sz) {
    if (comm_out && comm_sz > 0) comm_out[0] = '\0';
    if (cmd_out && cmd_sz > 0) cmd_out[0] = '\0';
    if (pid <= 0) return;

    char path[64];
    if (comm_out && comm_sz > 0) {
        snprintf(path, sizeof(path), "/proc/%d/comm", pid);
        bridge_read_file_str(path, comm_out, comm_sz);
    }
    if (cmd_out && cmd_sz > 0) {
        snprintf(path, sizeof(path), "/proc/%d/cmdline", pid);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            char raw[512];
            ssize_t n = read(fd, raw, sizeof(raw) - 1);
            close(fd);
            if (n > 0) {
                size_t out_i = 0;
                for (ssize_t i = 0; i < n && out_i + 1 < cmd_sz; i++) {
                    char ch = raw[i];
                    if (ch == '\0') {
                        if (i + 1 < n && out_i > 0 && cmd_out[out_i - 1] != ' ') {
                            cmd_out[out_i++] = ' ';
                        }
                    } else if ((unsigned char)ch >= 0x20 && ch != 0x7f) {
                        cmd_out[out_i++] = ch;
                    }
                }
                while (out_i > 0 && cmd_out[out_i - 1] == ' ') out_i--;
                cmd_out[out_i] = '\0';
            }
        }
    }
}

static void polkit_enrich_request(bridge_ctx_t *ctx, polkit_req_t *req) {
    int subject_pid = 0;
    int caller_pid = 0;
    const char *program = NULL;
    const char *detail_cmd = NULL;

    for (int i = 0; i < req->detail_count; i++) {
        const char *k = req->details[i].key;
        const char *v = req->details[i].val;
        if (strcmp(k, "polkit.subject-pid") == 0) {
            subject_pid = atoi(v);
        } else if (strcmp(k, "polkit.caller-pid") == 0) {
            caller_pid = atoi(v);
        } else if (strcmp(k, "program") == 0 && v[0]) {
            program = v;
        } else if (strcmp(k, "command_line") == 0 && v[0]) {
            detail_cmd = v;
        }
    }

    int target_pid = (subject_pid > 0) ? subject_pid : caller_pid;
    req->process_pid = target_pid;

    char proc_comm[128] = {0};
    char proc_cmd[512] = {0};
    if (target_pid > 0) {
        read_proc_info(target_pid, proc_comm, sizeof(proc_comm), proc_cmd, sizeof(proc_cmd));
    }

    if (detail_cmd && detail_cmd[0]) {
        snprintf(req->command_line, sizeof(req->command_line), "%s", detail_cmd);
    } else if (program && program[0]) {
        snprintf(req->command_line, sizeof(req->command_line), "%s", program);
    } else if (proc_cmd[0]) {
        snprintf(req->command_line, sizeof(req->command_line), "%s", proc_cmd);
    }

    if (program && program[0]) {
        const char *slash = strrchr(program, '/');
        snprintf(req->process_name, sizeof(req->process_name), "%s",
                 (slash && slash[1]) ? slash + 1 : program);
    } else if (proc_comm[0]) {
        snprintf(req->process_name, sizeof(req->process_name), "%s", proc_comm);
    }

    uid_t my_uid = getuid();
    int preferred_idx = 0;
    bool found_self = false;
    for (int i = 0; i < req->identity_count; i++) {
        polkit_identity_t *id = &req->identities[i];
        if (strcmp(id->kind, "unix-user") == 0) {
            struct passwd *pw = getpwuid(id->uid);
            if (pw && pw->pw_name && pw->pw_name[0]) {
                snprintf(id->username, sizeof(id->username), "%s", pw->pw_name);
                if (pw->pw_gecos && pw->pw_gecos[0]) {
                    char gecos[128];
                    snprintf(gecos, sizeof(gecos), "%s", pw->pw_gecos);
                    char *comma = strchr(gecos, ',');
                    if (comma) *comma = '\0';
                    snprintf(id->display_name, sizeof(id->display_name), "%s",
                             gecos[0] ? gecos : pw->pw_name);
                } else {
                    snprintf(id->display_name, sizeof(id->display_name), "%s", pw->pw_name);
                }
            } else if (!id->username[0]) {
                snprintf(id->username, sizeof(id->username), "%u", id->uid);
                snprintf(id->display_name, sizeof(id->display_name), "%u", id->uid);
            }
            id->has_fingerprint = polkit_user_has_fingerprint(ctx, id->username);
            if (!found_self && id->uid == my_uid) {
                preferred_idx = i;
                found_self = true;
            }
        }
    }

    if (req->identity_count == 0) {
        struct passwd *pw = getpwuid(my_uid);
        polkit_identity_t *id = &req->identities[0];
        snprintf(id->kind, sizeof(id->kind), "unix-user");
        id->uid = my_uid;
        snprintf(id->username, sizeof(id->username), "%s",
                 (pw && pw->pw_name && pw->pw_name[0]) ? pw->pw_name : "hcg");
        snprintf(id->display_name, sizeof(id->display_name), "%s", id->username);
        id->has_fingerprint = polkit_user_has_fingerprint(ctx, id->username);
        req->identity_count = 1;
        preferred_idx = 0;
    }

    req->selected_idx = preferred_idx;
    req->fp_available = req->identities[preferred_idx].has_fingerprint;
    snprintf(req->fp_state, sizeof(req->fp_state), "%s",
             req->fp_available ? "scanning" : "unavailable");
    req->fp_message[0] = '\0';
    req->fp_can_retry = false;
}

/* =========================================================================
 * JSON Serialization & Broadcast Helpers
 * ========================================================================= */
static void append_request_fields_json(sbuf_t *sb, const polkit_req_t *req) {
    const char *sel_user = (req->selected_idx >= 0 && req->selected_idx < req->identity_count)
        ? req->identities[req->selected_idx].username : "";

    sbuf_printf(sb, "\"requestId\":%llu,\"actionId\":", (unsigned long long)req->request_id);
    sbuf_append_json_str(sb, req->action_id);
    sbuf_append(sb, ",\"message\":");
    sbuf_append_json_str(sb, req->message);
    sbuf_append(sb, ",\"iconName\":");
    sbuf_append_json_str(sb, req->icon_name);
    sbuf_append(sb, ",\"processName\":");
    sbuf_append_json_str(sb, req->process_name);
    sbuf_printf(sb, ",\"processPid\":%d,\"commandLine\":", req->process_pid);
    sbuf_append_json_str(sb, req->command_line);
    sbuf_append(sb, ",\"selectedUser\":");
    sbuf_append_json_str(sb, sel_user);

    sbuf_append(sb, ",\"identities\":[");
    bool first_id = true;
    for (int i = 0; i < req->identity_count; i++) {
        const polkit_identity_t *id = &req->identities[i];
        if (!id->username[0]) continue;
        if (!first_id) sbuf_append_char(sb, ',');
        first_id = false;
        sbuf_append(sb, "{\"username\":");
        sbuf_append_json_str(sb, id->username);
        sbuf_printf(sb, ",\"uid\":%u,\"displayName\":", id->uid);
        sbuf_append_json_str(sb, id->display_name[0] ? id->display_name : id->username);
        sbuf_printf(sb, ",\"hasFingerprint\":%s}", id->has_fingerprint ? "true" : "false");
    }
    sbuf_append(sb, "],\"details\":[");
    bool first_det = true;
    for (int i = 0; i < req->detail_count; i++) {
        const char *k = req->details[i].key;
        const char *v = req->details[i].val;
        /* Filter internal polkit metadata keys from user-facing details */
        if (strncmp(k, "polkit.", 7) == 0) continue;
        if (!k[0] || !v[0]) continue;
        if (!first_det) sbuf_append_char(sb, ',');
        first_det = false;
        sbuf_append(sb, "{\"key\":");
        sbuf_append_json_str(sb, k);
        sbuf_append(sb, ",\"value\":");
        sbuf_append_json_str(sb, v);
        sbuf_append_char(sb, '}');
    }
    sbuf_append(sb, "]");

    sbuf_printf(sb, ",\"fpAvailable\":%s,\"fpState\":",
                req->fp_available ? "true" : "false");
    sbuf_append_json_str(sb, req->fp_state[0] ? req->fp_state : "unavailable");
    sbuf_append(sb, ",\"fpMessage\":");
    sbuf_append_json_str(sb, req->fp_message);
    sbuf_printf(sb, ",\"fpCanRetry\":%s", req->fp_can_retry ? "true" : "false");
}

static char *build_polkit_request_event_json(const polkit_req_t *req) {
    sbuf_t sb;
    sbuf_init(&sb, 1024);
    sbuf_append(&sb, "{\"event\":\"polkit_auth_request\",");
    append_request_fields_json(&sb, req);
    sbuf_append_char(&sb, '}');
    return sbuf_detach(&sb);
}

static void broadcast_fp_status(bridge_ctx_t *ctx, uint64_t request_id,
                                const char *state, const char *message, bool can_retry) {
    sbuf_t sb;
    sbuf_init(&sb, 256);
    sbuf_printf(&sb, "{\"event\":\"polkit_fp_status\",\"requestId\":%llu,\"state\":",
                (unsigned long long)request_id);
    sbuf_append_json_str(&sb, state ? state : "failed");
    sbuf_append(&sb, ",\"message\":");
    sbuf_append_json_str(&sb, message ? message : "");
    sbuf_printf(&sb, ",\"canRetry\":%s}", can_retry ? "true" : "false");
    bridge_broadcast(ctx, BRIDGE_SOCK_AUTH, TOPIC_POLKIT, sb.data);
    sbuf_free(&sb);
}

static void broadcast_auth_result(bridge_ctx_t *ctx, uint64_t request_id,
                                  bool authorized, const char *method) {
    sbuf_t sb;
    sbuf_init(&sb, 192);
    sbuf_printf(&sb, "{\"event\":\"polkit_auth_result\",\"requestId\":%llu,\"authorized\":%s,\"method\":",
                (unsigned long long)request_id, authorized ? "true" : "false");
    sbuf_append_json_str(&sb, method ? method : "");
    sbuf_append_char(&sb, '}');
    bridge_broadcast(ctx, BRIDGE_SOCK_AUTH, TOPIC_POLKIT, sb.data);
    sbuf_free(&sb);
}

static void broadcast_auth_cancelled(bridge_ctx_t *ctx, uint64_t request_id, const char *reason) {
    sbuf_t sb;
    sbuf_init(&sb, 160);
    sbuf_printf(&sb, "{\"event\":\"polkit_auth_cancelled\",\"requestId\":%llu,\"reason\":",
                (unsigned long long)request_id);
    sbuf_append_json_str(&sb, reason ? reason : "user");
    sbuf_append_char(&sb, '}');
    bridge_broadcast(ctx, BRIDGE_SOCK_AUTH, TOPIC_POLKIT, sb.data);
    sbuf_free(&sb);
}

/* =========================================================================
 * polkit-agent-helper-1 Socket & Unit Lifecycle
 * ========================================================================= */
static bool send_all_fd(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, buf + off, len - off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == ENOTSOCK) {
                n = write(fd, buf + off, len - off);
                if (n < 0) {
                    if (errno == EINTR) continue;
                    return false;
                }
            } else {
                return false;
            }
        }
        if (n == 0) return false;
        off += (size_t)n;
    }
    return true;
}

static int connect_polkit_helper(const char *username, const char *cookie, pid_t *out_child_pid) {
    if (out_child_pid) *out_child_pid = -1;
    if (!username || !username[0] || !cookie || !cookie[0]) return -1;

    /* Preferred path on Polkit 126+: socket-activated /run/polkit/agent-helper.socket */
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd >= 0) {
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", POLKIT_HELPER_SOCK);
        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            char init_buf[768];
            int n = snprintf(init_buf, sizeof(init_buf), "%s\n%s\n", username, cookie);
            bool ok = (n > 0 && (size_t)n < sizeof(init_buf) &&
                       send_all_fd(fd, init_buf, (size_t)n));
            explicit_bzero(init_buf, sizeof(init_buf));
            if (ok) return fd;
            close(fd);
            return -1;
        }
        close(fd);
    }

    /* Fallback path: spawn SUID /usr/lib/polkit-1/polkit-agent-helper-1 */
    if (access(POLKIT_HELPER_BIN, X_OK) != 0) return -1;
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) < 0) return -1;
    pid_t pid = fork();
    if (pid < 0) {
        close(sv[0]);
        close(sv[1]);
        return -1;
    }
    if (pid == 0) {
        dup2(sv[1], STDIN_FILENO);
        dup2(sv[1], STDOUT_FILENO);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        close(sv[0]);
        close(sv[1]);
        execl(POLKIT_HELPER_BIN, POLKIT_HELPER_BIN, username, (char *)NULL);
        _exit(127);
    }
    close(sv[1]);
    if (out_child_pid) *out_child_pid = pid;

    char cookie_line[600];
    int n = snprintf(cookie_line, sizeof(cookie_line), "%s\n", cookie);
    bool ok = (n > 0 && (size_t)n < sizeof(cookie_line) &&
               send_all_fd(sv[0], cookie_line, (size_t)n));
    explicit_bzero(cookie_line, sizeof(cookie_line));
    if (!ok) {
        close(sv[0]);
        kill(pid, SIGTERM);
        int st = 0;
        waitpid(pid, &st, 0);
        if (out_child_pid) *out_child_pid = -1;
        return -1;
    }
    return sv[0];
}

/* Terminates any lingering systemd socket-activated polkit-agent-helper@*.service
 * spawned by THIS process via SIGTERM BEFORE the caller closes its socket fd, so:
 *   1. pam_fprintd.so receives SIGTERM via signalfd and releases fprintd immediately
 *      instead of holding Goodix QTEE for 30s.
 *   2. polkit-agent-helper-1 blocked in fgets(PAM_PROMPT_ECHO_OFF) exits via SIGTERM
 *      instead of EOF -> PAM_CONV_ERR -> spurious pam_faillock authfail count. */
static void stop_our_polkit_helper_units_sync(void) {
    sd_bus *bus = NULL;
    if (sd_bus_open_system(&bus) < 0 || !bus) return;

    char needle1[32], needle2[32];
    snprintf(needle1, sizeof(needle1), "-%d_", (int)getpid());
    snprintf(needle2, sizeof(needle2), "-%d-", (int)getpid());

    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *m = NULL;
    sd_bus_message *reply = NULL;
    if (sd_bus_message_new_method_call(bus, &m,
                                       "org.freedesktop.systemd1",
                                       "/org/freedesktop/systemd1",
                                       "org.freedesktop.systemd1.Manager",
                                       "ListUnitsByPatterns") >= 0) {
        const char *states[] = { "active", "activating", NULL };
        const char *patterns[] = { "polkit-agent-helper@*", NULL };
        if (sd_bus_message_append_strv(m, (char **)states) >= 0 &&
            sd_bus_message_append_strv(m, (char **)patterns) >= 0 &&
            sd_bus_call(bus, m, 3000000ULL, &err, &reply) >= 0 && reply) {
            if (sd_bus_message_enter_container(reply, 'a', "(ssssssouso)") >= 0) {
                const char *unit_name = NULL;
                const char *s2, *s3, *s4, *s5, *s6, *s7, *s9, *s10;
                uint32_t job_id = 0;
                char stopped_units[8][128];
                int stopped_count = 0;
                while (sd_bus_message_read(reply, "(ssssssouso)",
                                           &unit_name, &s2, &s3, &s4, &s5, &s6,
                                           &s7, &job_id, &s9, &s10) > 0) {
                    if (unit_name &&
                        (strstr(unit_name, needle1) || strstr(unit_name, needle2))) {
                        sd_bus_error serr = SD_BUS_ERROR_NULL;
                        sd_bus_message *srep = NULL;
                        (void)sd_bus_call_method(bus,
                                                 "org.freedesktop.systemd1",
                                                 "/org/freedesktop/systemd1",
                                                 "org.freedesktop.systemd1.Manager",
                                                 "StopUnit",
                                                 &serr, &srep, "ss",
                                                 unit_name, "replace");
                        sd_bus_message_unref(srep);
                        sd_bus_error_free(&serr);
                        if (stopped_count < 8) {
                            snprintf(stopped_units[stopped_count++],
                                     sizeof(stopped_units[0]), "%s", unit_name);
                        }
                    }
                }
                sd_bus_message_exit_container(reply);
                if (stopped_count > 0) {
                    /* Clear transient SIGTERM failure state so systemctl --failed stays clean */
                    usleep(120000);
                    for (int i = 0; i < stopped_count; i++) {
                        sd_bus_error rerr = SD_BUS_ERROR_NULL;
                        sd_bus_message *rrep = NULL;
                        (void)sd_bus_call_method(bus,
                                                 "org.freedesktop.systemd1",
                                                 "/org/freedesktop/systemd1",
                                                 "org.freedesktop.systemd1.Manager",
                                                 "ResetFailedUnit",
                                                 &rerr, &rrep, "s",
                                                 stopped_units[i]);
                        sd_bus_message_unref(rrep);
                        sd_bus_error_free(&rerr);
                    }
                }
            }
        }
    }
    sd_bus_message_unref(m);
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    sd_bus_flush_close_unref(bus);
}

static void close_primary_helper_locked(bridge_polkit_mgr_t *mgr, polkit_req_t *req,
                                        bool stop_systemd) {
    (void)mgr;
    (void)stop_systemd;
    if (!req) return;
    /* Incrementing primary_gen signals primary_helper_thread (the sole owner of fd)
     * to terminate the helper cleanly via SIGTERM (StopUnit/kill) before closing fd. */
    req->primary_gen++;
    req->primary_holding_fp = false;
    req->primary_waiting_pw = false;
    req->primary_fd = -1;
    req->primary_child_pid = -1;
}

/* =========================================================================
 * Request Resolution & Queue Advancement
 * ========================================================================= */
static void start_primary_helper_locked(bridge_polkit_mgr_t *mgr, polkit_req_t *req);

static void resolve_request_locked(bridge_polkit_mgr_t *mgr, polkit_req_t *req,
                                   bool authorized, const char *method,
                                   const char *cancel_reason) {
    if (!mgr || !req || req->resolved) return;
    req->resolved = true;
    req->authorized = authorized;
    snprintf(req->auth_method, sizeof(req->auth_method), "%s", method ? method : "");
    snprintf(req->cancel_reason, sizeof(req->cancel_reason), "%s", cancel_reason ? cancel_reason : "");

    close_primary_helper_locked(mgr, req, true);

    /* Remove from active or pending queue */
    if (mgr->active == req) {
        mgr->active = NULL;
        /* Pop next queued request if any */
        if (mgr->queue_head) {
            mgr->active = mgr->queue_head;
            mgr->queue_head = mgr->active->next;
            if (!mgr->queue_head) mgr->queue_tail = NULL;
            mgr->active->next = NULL;
        }
    } else {
        polkit_req_t *prev = NULL, *cur = mgr->queue_head;
        while (cur) {
            if (cur == req) {
                if (prev) prev->next = cur->next;
                else mgr->queue_head = cur->next;
                if (mgr->queue_tail == cur) mgr->queue_tail = prev;
                cur->next = NULL;
                break;
            }
            prev = cur;
            cur = cur->next;
        }
    }

    /* Enqueue onto done_list so polkit_thread sends the D-Bus reply & frees req */
    req->next = NULL;
    if (mgr->done_tail) mgr->done_tail->next = req;
    else mgr->done_head = req;
    mgr->done_tail = req;

    polkit_wake(mgr);
}

static void activate_next_if_ready(bridge_polkit_mgr_t *mgr) {
    if (!mgr) return;
    char *ev_json = NULL;
    pthread_mutex_lock(&mgr->lock);
    if (mgr->active && !mgr->active->resolved && mgr->active->primary_gen == 0) {
        start_primary_helper_locked(mgr, mgr->active);
        ev_json = build_polkit_request_event_json(mgr->active);
    }
    pthread_mutex_unlock(&mgr->lock);

    if (ev_json) {
        bridge_broadcast(mgr->ctx, BRIDGE_SOCK_AUTH, TOPIC_POLKIT, ev_json);
        free(ev_json);
    }
}

/* =========================================================================
 * Primary Helper Worker Thread (Fingerprint-first pam_fprintd -> Password)
 * ========================================================================= */
typedef struct primary_worker_arg {
    bridge_polkit_mgr_t *mgr;
    uint64_t request_id;
    uint64_t gen;
    int fd;
    pid_t child_pid;
    bool had_fp;
} primary_worker_arg_t;

static void classify_fp_info(const char *msg, const char **out_state) {
    if (!msg) {
        *out_state = "scanning";
        return;
    }
    if (strcasestr(msg, "again") || strcasestr(msg, "short") ||
        strcasestr(msg, "fast") || strcasestr(msg, "center") ||
        strcasestr(msg, "remove") || strcasestr(msg, "retry") ||
        strcasestr(msg, "re-place")) {
        *out_state = "retry";
    } else {
        *out_state = "scanning";
    }
}

static void *primary_helper_thread(void *arg) {
    primary_worker_arg_t *wa = arg;
    bridge_polkit_mgr_t *mgr = wa->mgr;
    bridge_ctx_t *ctx = mgr->ctx;
    uint64_t req_id = wa->request_id;
    uint64_t gen = wa->gen;
    int fd = wa->fd;
    pid_t child_pid = wa->child_pid;
    bool had_fp = wa->had_fp;
    free(wa);

    char buf[4096];
    size_t len = 0;
    bool fp_timed_out = false;
    bool fp_saw_activity = false;
    bool saw_prompt = false;
    bool succeeded = false;
    char last_msg[256] = {0};

    bool helper_exited_naturally = false;

    while (!ctx->stop_requested) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, 50);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }

        pthread_mutex_lock(&mgr->lock);
        bool still_valid = (mgr->active && mgr->active->request_id == req_id &&
                            !mgr->active->resolved && mgr->active->primary_gen == gen);
        pthread_mutex_unlock(&mgr->lock);
        if (!still_valid) break;

        if (pr == 0) continue;
        if (pfd.revents & (POLLERR | POLLNVAL)) {
            helper_exited_naturally = true;
            break;
        }
        if (!(pfd.revents & (POLLIN | POLLHUP))) continue;

        ssize_t n = read(fd, buf + len, sizeof(buf) - 1 - len);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            helper_exited_naturally = true;
            break;
        }
        len += (size_t)n;
        buf[len] = '\0';

        char *start = buf;
        char *nl = NULL;
        while ((nl = strchr(start, '\n')) != NULL) {
            *nl = '\0';
            if (nl > start && nl[-1] == '\r') nl[-1] = '\0';

            if (strncmp(start, "PAM_TEXT_INFO ", 14) == 0) {
                const char *msg = start + 14;
                snprintf(last_msg, sizeof(last_msg), "%s", msg);
                if (!saw_prompt) {
                    const char *st = "scanning";
                    classify_fp_info(msg, &st);
                    fp_saw_activity = true;
                    bool emit = false;
                    pthread_mutex_lock(&mgr->lock);
                    if (mgr->active && mgr->active->request_id == req_id &&
                        !mgr->active->resolved && mgr->active->primary_gen == gen) {
                        mgr->active->primary_holding_fp = true;
                        snprintf(mgr->active->fp_state, sizeof(mgr->active->fp_state), "%s", st);
                        snprintf(mgr->active->fp_message, sizeof(mgr->active->fp_message), "%s", msg);
                        mgr->active->fp_can_retry = false;
                        emit = true;
                    }
                    pthread_mutex_unlock(&mgr->lock);
                    if (emit) broadcast_fp_status(ctx, req_id, st, msg, false);
                }
            } else if (strncmp(start, "PAM_ERROR_MSG ", 14) == 0) {
                const char *msg = start + 14;
                snprintf(last_msg, sizeof(last_msg), "%s", msg);
                if (!saw_prompt) {
                    fp_saw_activity = true;
                    const char *st = "retry";
                    if (strcasestr(msg, "timed out") || strcasestr(msg, "timeout")) {
                        fp_timed_out = true;
                        st = "timeout";
                    } else if (strcasestr(msg, "match") || strcasestr(msg, "failed")) {
                        st = "no_match";
                    }
                    bool emit = false;
                    pthread_mutex_lock(&mgr->lock);
                    if (mgr->active && mgr->active->request_id == req_id &&
                        !mgr->active->resolved && mgr->active->primary_gen == gen) {
                        snprintf(mgr->active->fp_state, sizeof(mgr->active->fp_state), "%s", st);
                        snprintf(mgr->active->fp_message, sizeof(mgr->active->fp_message), "%s", msg);
                        mgr->active->fp_can_retry = false;
                        emit = true;
                    }
                    pthread_mutex_unlock(&mgr->lock);
                    if (emit) broadcast_fp_status(ctx, req_id, st, msg, false);
                }
            } else if (strncmp(start, "PAM_PROMPT_ECHO_OFF", 19) == 0 ||
                       strncmp(start, "PAM_PROMPT_ECHO_ON", 18) == 0) {
                saw_prompt = true;
                bool emit_fp_done = false;
                const char *done_state = fp_timed_out ? "timeout" : "failed";
                pthread_mutex_lock(&mgr->lock);
                if (mgr->active && mgr->active->request_id == req_id &&
                    !mgr->active->resolved && mgr->active->primary_gen == gen) {
                    mgr->active->primary_holding_fp = false;
                    mgr->active->primary_waiting_pw = true;
                    if (had_fp) {
                        if (!fp_saw_activity) {
                            /* fprintd was busy (e.g., lockscreen or another claim) or skipped */
                            done_state = "unavailable";
                        }
                        snprintf(mgr->active->fp_state, sizeof(mgr->active->fp_state), "%s", done_state);
                        snprintf(mgr->active->fp_message, sizeof(mgr->active->fp_message), "%s", last_msg);
                        mgr->active->fp_can_retry = true;
                        emit_fp_done = true;
                    }
                }
                pthread_mutex_unlock(&mgr->lock);
                if (emit_fp_done) {
                    broadcast_fp_status(ctx, req_id, done_state, last_msg, true);
                }
                /* pam_fprintd has finished and PAM reached password prompt.
                 * Exit and SIGTERM this helper cleanly now (before close(fd)) so it never
                 * sits idle or triggers PAM_CONV_ERR -> pam_faillock on later cancel;
                 * polkit_auth_password opens its own dedicated helper when user submits. */
                break;
            } else if (strcmp(start, "SUCCESS") == 0) {
                succeeded = true;
                helper_exited_naturally = true;
                break;
            } else if (strcmp(start, "FAILURE") == 0) {
                helper_exited_naturally = true;
                break;
            }

            start = nl + 1;
        }
        if (succeeded || saw_prompt || helper_exited_naturally) break;

        size_t rem = len - (size_t)(start - buf);
        if (rem > 0 && start != buf) {
            memmove(buf, start, rem);
        }
        len = rem;
        buf[len] = '\0';
    }

    if (succeeded) {
        bool won = false;
        pthread_mutex_lock(&mgr->lock);
        if (mgr->active && mgr->active->request_id == req_id &&
            !mgr->active->resolved && mgr->active->primary_gen == gen) {
            mgr->active->primary_holding_fp = false;
            mgr->active->primary_waiting_pw = false;
            mgr->active->primary_fd = -1;
            mgr->active->primary_child_pid = -1;
            snprintf(mgr->active->fp_state, sizeof(mgr->active->fp_state), "matched");
            resolve_request_locked(mgr, mgr->active, true, "fingerprint", "");
            won = true;
        }
        pthread_mutex_unlock(&mgr->lock);
        if (won) {
            broadcast_fp_status(ctx, req_id, "matched", "", false);
            broadcast_auth_result(ctx, req_id, true, "fingerprint");
            activate_next_if_ready(mgr);
        }
    } else {
        bool emit_fail = false;
        pthread_mutex_lock(&mgr->lock);
        if (mgr->active && mgr->active->request_id == req_id &&
            !mgr->active->resolved && mgr->active->primary_gen == gen) {
            if (mgr->active->primary_fd == fd) {
                mgr->active->primary_fd = -1;
            }
            mgr->active->primary_child_pid = -1;
            mgr->active->primary_holding_fp = false;
            mgr->active->primary_waiting_pw = false;
            if (had_fp && !saw_prompt) {
                snprintf(mgr->active->fp_state, sizeof(mgr->active->fp_state), "failed");
                mgr->active->fp_can_retry = true;
                emit_fail = true;
            }
        }
        pthread_mutex_unlock(&mgr->lock);
        if (emit_fail) {
            broadcast_fp_status(ctx, req_id, "failed", last_msg, true);
        }
    }

    /* Terminate the helper via SIGTERM BEFORE closing fd so pam_fprintd releases fprintd
     * immediately and polkit-agent-helper-1 never hits EOF -> PAM_CONV_ERR -> pam_faillock! */
    if (!helper_exited_naturally) {
        if (child_pid > 0) {
            kill(child_pid, SIGTERM);
        } else {
            /* Do not interrupt an in-flight password submission helper on the same PID */
            bool pw_busy = false;
            for (int wait_i = 0; wait_i < 20; wait_i++) {
                pthread_mutex_lock(&mgr->lock);
                pw_busy = (mgr->active && mgr->active->request_id == req_id &&
                           !mgr->active->resolved && mgr->active->pw_in_progress);
                pthread_mutex_unlock(&mgr->lock);
                if (!pw_busy) break;
                usleep(50000);
            }
            if (!pw_busy) {
                stop_our_polkit_helper_units_sync();
                /* Wait briefly for peer EOF after SIGTERM before closing our end */
                struct pollfd epfd = { .fd = fd, .events = POLLIN, .revents = 0 };
                (void)poll(&epfd, 1, 150);
            }
        }
    }

    /* Sole owner of fd: close cleanly now */
    close(fd);
    if (child_pid > 0) {
        int st = 0;
        waitpid(child_pid, &st, 0);
    }
    return NULL;
}

static void start_primary_helper_locked(bridge_polkit_mgr_t *mgr, polkit_req_t *req) {
    if (!mgr || !req || req->resolved) return;

    close_primary_helper_locked(mgr, req, true);

    const char *user = (req->selected_idx >= 0 && req->selected_idx < req->identity_count)
        ? req->identities[req->selected_idx].username : "hcg";
    bool has_fp = (req->selected_idx >= 0 && req->selected_idx < req->identity_count)
        ? req->identities[req->selected_idx].has_fingerprint : false;

    req->fp_available = has_fp;
    if (!has_fp) {
        snprintf(req->fp_state, sizeof(req->fp_state), "unavailable");
        req->fp_message[0] = '\0';
        req->fp_can_retry = false;
        req->primary_gen++;
        /* No enrolled fingerprint: no need to keep an idle helper open until password submit */
        return;
    }

    /* Do not start pam_fprintd if Android lockscreen/enrollment is actively using fprintd */
    if (mgr->ctx && (mgr->ctx->fp_verifying || mgr->ctx->fp_enrolling)) {
        snprintf(req->fp_state, sizeof(req->fp_state), "unavailable");
        req->fp_message[0] = '\0';
        req->fp_can_retry = true;
        req->primary_gen++;
        return;
    }

    pid_t child_pid = -1;
    int fd = connect_polkit_helper(user, req->cookie, &child_pid);
    if (fd < 0) {
        snprintf(req->fp_state, sizeof(req->fp_state), "unavailable");
        req->fp_message[0] = '\0';
        req->fp_can_retry = true;
        req->primary_gen++;
        return;
    }

    req->primary_fd = fd;
    req->primary_child_pid = child_pid;
    req->primary_holding_fp = true;
    req->primary_waiting_pw = false;
    req->primary_gen++;
    snprintf(req->fp_state, sizeof(req->fp_state), "scanning");
    req->fp_message[0] = '\0';
    req->fp_can_retry = false;

    primary_worker_arg_t *wa = calloc(1, sizeof(*wa));
    if (!wa) {
        req->primary_fd = -1;
        req->primary_holding_fp = false;
        close(fd);
        if (child_pid > 0) {
            kill(child_pid, SIGTERM);
            req->primary_child_pid = -1;
        }
        return;
    }
    wa->mgr = mgr;
    wa->request_id = req->request_id;
    wa->gen = req->primary_gen;
    wa->fd = fd;
    wa->child_pid = child_pid;
    wa->had_fp = has_fp;

    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &attr, primary_helper_thread, wa) != 0) {
        free(wa);
        req->primary_fd = -1;
        req->primary_holding_fp = false;
        close(fd);
        if (child_pid > 0) {
            kill(child_pid, SIGTERM);
            req->primary_child_pid = -1;
        }
    }
    pthread_attr_destroy(&attr);
}

/* =========================================================================
 * Synchronous Password Verification through polkit-agent-helper-1
 * ========================================================================= */
static bool temp_claim_fprintd(const char *user, sd_bus **out_bus, char *out_dev, size_t dev_sz) {
    *out_bus = NULL;
    out_dev[0] = '\0';
    if (!user || !user[0]) return false;

    sd_bus *bus = NULL;
    if (sd_bus_open_system(&bus) < 0 || !bus) return false;

    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    if (sd_bus_call_method(bus, FP_SVC, FP_MGR_PATH, FP_MGR_IF, "GetDefaultDevice",
                           &err, &reply, "") >= 0 && reply) {
        const char *p = NULL;
        if (sd_bus_message_read(reply, "o", &p) >= 0 && p && p[0]) {
            snprintf(out_dev, dev_sz, "%s", p);
        }
    }
    sd_bus_message_unref(reply);
    reply = NULL;
    sd_bus_error_free(&err);

    if (!out_dev[0]) {
        sd_bus_flush_close_unref(bus);
        return false;
    }

    int rc = sd_bus_call_method(bus, FP_SVC, out_dev, FP_DEV_IF, "Claim",
                                &err, &reply, "s", user);
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    if (rc < 0) {
        /* AlreadyInUse means someone else already holds fprintd, so pam_fprintd will skip! */
        sd_bus_flush_close_unref(bus);
        out_dev[0] = '\0';
        return false;
    }
    *out_bus = bus;
    return true;
}

static void temp_release_fprintd(sd_bus **busp, const char *dev) {
    if (!busp || !*busp) return;
    if (dev && dev[0]) {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_message *reply = NULL;
        (void)sd_bus_call_method(*busp, FP_SVC, dev, FP_DEV_IF, "Release",
                                 &err, &reply, "");
        sd_bus_message_unref(reply);
        sd_bus_error_free(&err);
    }
    sd_bus_flush_close_unref(*busp);
    *busp = NULL;
}

static bool run_password_helper(bridge_polkit_mgr_t *mgr, uint64_t req_id,
                                const char *user, const char *cookie,
                                const char *password, bool need_temp_fp_claim,
                                char *err_out, size_t err_sz) {
    if (err_out && err_sz > 0) err_out[0] = '\0';

    sd_bus *fp_bus = NULL;
    char fp_dev[256] = {0};
    if (need_temp_fp_claim) {
        (void)temp_claim_fprintd(user, &fp_bus, fp_dev, sizeof(fp_dev));
    }

    pid_t child_pid = -1;
    int fd = connect_polkit_helper(user, cookie, &child_pid);
    if (fd < 0) {
        temp_release_fprintd(&fp_bus, fp_dev);
        if (err_out && err_sz > 0) snprintf(err_out, err_sz, "helper_unavailable");
        return false;
    }

    char buf[4096];
    size_t len = 0;
    bool pw_sent = false;
    bool success = false;
    bool done = false;
    char last_err[256] = {0};
    int64_t deadline = polkit_mono_ms() + 15000LL;

    while (!done && !mgr->ctx->stop_requested && polkit_mono_ms() < deadline) {
        pthread_mutex_lock(&mgr->lock);
        bool still_active = (mgr->active && mgr->active->request_id == req_id &&
                             !mgr->active->resolved);
        pthread_mutex_unlock(&mgr->lock);
        if (!still_active) break;

        struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, 200);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;
        if (pfd.revents & (POLLERR | POLLNVAL)) break;
        if (!(pfd.revents & (POLLIN | POLLHUP))) continue;

        ssize_t n = read(fd, buf + len, sizeof(buf) - 1 - len);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        len += (size_t)n;
        buf[len] = '\0';

        char *start = buf;
        char *nl = NULL;
        while ((nl = strchr(start, '\n')) != NULL) {
            *nl = '\0';
            if (nl > start && nl[-1] == '\r') nl[-1] = '\0';

            if (strncmp(start, "PAM_PROMPT_ECHO_OFF", 19) == 0 ||
                strncmp(start, "PAM_PROMPT_ECHO_ON", 18) == 0) {
                /* pam_fprintd has been skipped; release temporary claim immediately */
                temp_release_fprintd(&fp_bus, fp_dev);
                if (!pw_sent) {
                    size_t pw_len = strlen(password);
                    char *line = malloc(pw_len + 2);
                    if (!line) {
                        done = true;
                        break;
                    }
                    memcpy(line, password, pw_len);
                    line[pw_len] = '\n';
                    line[pw_len + 1] = '\0';
                    bool ok = send_all_fd(fd, line, pw_len + 1);
                    explicit_bzero(line, pw_len + 1);
                    free(line);
                    if (!ok) {
                        done = true;
                        break;
                    }
                    pw_sent = true;
                }
            } else if (strncmp(start, "PAM_ERROR_MSG ", 14) == 0) {
                if (pw_sent) {
                    snprintf(last_err, sizeof(last_err), "%s", start + 14);
                }
            } else if (strcmp(start, "SUCCESS") == 0) {
                success = true;
                done = true;
                break;
            } else if (strcmp(start, "FAILURE") == 0) {
                done = true;
                break;
            }

            start = nl + 1;
        }

        size_t rem = len - (size_t)(start - buf);
        if (rem > 0 && start != buf) {
            memmove(buf, start, rem);
        }
        len = rem;
        buf[len] = '\0';
    }

    temp_release_fprintd(&fp_bus, fp_dev);
    close(fd);
    if (child_pid > 0) {
        if (!done) kill(child_pid, SIGTERM);
        int st = 0;
        waitpid(child_pid, &st, 0);
    }

    if (!success && err_out && err_sz > 0) {
        snprintf(err_out, err_sz, "%s", last_err[0] ? last_err : "authentication_failed");
    }
    return success;
}

/* =========================================================================
 * Enqueue Incoming Polkit Request (Direct D-Bus or Session Relay)
 * ========================================================================= */
static uint64_t enqueue_polkit_request(bridge_polkit_mgr_t *mgr, polkit_req_t *req) {
    polkit_enrich_request(mgr->ctx, req);

    char *ev_json = NULL;
    pthread_mutex_lock(&mgr->lock);
    req->request_id = ++mgr->next_request_id;
    req->primary_fd = -1;
    req->primary_child_pid = -1;

    if (!mgr->active) {
        mgr->active = req;
        start_primary_helper_locked(mgr, req);
        ev_json = build_polkit_request_event_json(req);
    } else {
        req->next = NULL;
        if (mgr->queue_tail) mgr->queue_tail->next = req;
        else mgr->queue_head = req;
        mgr->queue_tail = req;
    }
    uint64_t rid = req->request_id;
    pthread_mutex_unlock(&mgr->lock);

    if (ev_json) {
        bridge_broadcast(mgr->ctx, BRIDGE_SOCK_AUTH, TOPIC_POLKIT, ev_json);
        free(ev_json);
    }
    return rid;
}

/* =========================================================================
 * D-Bus AuthenticationAgent Methods (polkit_thread)
 * ========================================================================= */
static int parse_begin_auth_dbus_msg(sd_bus_message *m, polkit_req_t *req) {
    const char *action_id = NULL, *message = NULL, *icon_name = NULL, *cookie = NULL;
    int r = sd_bus_message_read(m, "sss", &action_id, &message, &icon_name);
    if (r < 0) return r;

    snprintf(req->action_id, sizeof(req->action_id), "%s", action_id ? action_id : "");
    snprintf(req->message, sizeof(req->message), "%s", message ? message : "");
    snprintf(req->icon_name, sizeof(req->icon_name), "%s", icon_name ? icon_name : "");

    r = sd_bus_message_enter_container(m, 'a', "{ss}");
    if (r < 0) return r;
    while (sd_bus_message_enter_container(m, 'e', "ss") > 0) {
        const char *k = NULL, *v = NULL;
        if (sd_bus_message_read(m, "ss", &k, &v) >= 0 && k && v &&
            req->detail_count < POLKIT_MAX_DETAILS) {
            snprintf(req->details[req->detail_count].key,
                     sizeof(req->details[0].key), "%s", k);
            snprintf(req->details[req->detail_count].val,
                     sizeof(req->details[0].val), "%s", v);
            req->detail_count++;
        }
        sd_bus_message_exit_container(m);
    }
    sd_bus_message_exit_container(m);

    r = sd_bus_message_read(m, "s", &cookie);
    if (r < 0) return r;
    snprintf(req->cookie, sizeof(req->cookie), "%s", cookie ? cookie : "");

    r = sd_bus_message_enter_container(m, 'a', "(sa{sv})");
    if (r < 0) return r;
    while (sd_bus_message_enter_container(m, 'r', "sa{sv}") > 0) {
        const char *kind = NULL;
        if (sd_bus_message_read(m, "s", &kind) >= 0 &&
            sd_bus_message_enter_container(m, 'a', "{sv}") >= 0) {
            uint32_t uid = 0;
            bool have_uid = false;
            while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
                const char *dk = NULL;
                if (sd_bus_message_read(m, "s", &dk) >= 0 && dk) {
                    if (strcmp(dk, "uid") == 0 &&
                        sd_bus_message_read(m, "v", "u", &uid) >= 0) {
                        have_uid = true;
                    } else {
                        sd_bus_message_skip(m, "v");
                    }
                }
                sd_bus_message_exit_container(m);
            }
            sd_bus_message_exit_container(m);

            if (kind && strcmp(kind, "unix-user") == 0 && have_uid &&
                req->identity_count < POLKIT_MAX_IDENTITIES) {
                polkit_identity_t *id = &req->identities[req->identity_count++];
                snprintf(id->kind, sizeof(id->kind), "unix-user");
                id->uid = uid;
            }
        }
        sd_bus_message_exit_container(m);
    }
    sd_bus_message_exit_container(m);
    return 0;
}

static int on_begin_authentication(sd_bus_message *m, void *userdata, sd_bus_error *ret_err) {
    (void)ret_err;
    bridge_polkit_mgr_t *mgr = userdata;
    polkit_req_t *req = calloc(1, sizeof(*req));
    if (!req) {
        return sd_bus_reply_method_errorf(m, POLKIT_ERR_FAILED, "Out of memory");
    }

    if (parse_begin_auth_dbus_msg(m, req) < 0 || !req->cookie[0]) {
        free(req);
        return sd_bus_reply_method_errorf(m, POLKIT_ERR_FAILED, "Invalid BeginAuthentication arguments");
    }

    req->dbus_msg = sd_bus_message_ref(m);
    uint64_t rid = enqueue_polkit_request(mgr, req);
    fprintf(stderr, "[robot-linux-bridge] polkit BeginAuthentication id=%llu action=%s user=%s fp=%s\n",
            (unsigned long long)rid, req->action_id,
            req->identity_count > 0 ? req->identities[req->selected_idx].username : "?",
            req->fp_available ? "yes" : "no");
    /* Return 1 (handled asynchronously; reply sent later via done_head queue) */
    return 1;
}

static int on_cancel_authentication(sd_bus_message *m, void *userdata, sd_bus_error *ret_err) {
    (void)ret_err;
    bridge_polkit_mgr_t *mgr = userdata;
    const char *cookie = NULL;
    if (sd_bus_message_read(m, "s", &cookie) < 0 || !cookie || !cookie[0]) {
        return sd_bus_reply_method_return(m, "");
    }

    uint64_t cancelled_id = 0;
    pthread_mutex_lock(&mgr->lock);
    polkit_req_t *target = NULL;
    if (mgr->active && strcmp(mgr->active->cookie, cookie) == 0) {
        target = mgr->active;
    } else {
        for (polkit_req_t *it = mgr->queue_head; it; it = it->next) {
            if (strcmp(it->cookie, cookie) == 0) {
                target = it;
                break;
            }
        }
    }
    if (target && !target->resolved) {
        cancelled_id = target->request_id;
        resolve_request_locked(mgr, target, false, "", "polkitd");
    }
    pthread_mutex_unlock(&mgr->lock);

    if (cancelled_id != 0) {
        fprintf(stderr, "[robot-linux-bridge] polkit CancelAuthentication id=%llu\n",
                (unsigned long long)cancelled_id);
        broadcast_auth_cancelled(mgr->ctx, cancelled_id, "polkitd");
        activate_next_if_ready(mgr);
    }
    return sd_bus_reply_method_return(m, "");
}

static const sd_bus_vtable kPolkitAgentVtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("BeginAuthentication", "sssa{ss}sa(sa{sv})", "",
                  on_begin_authentication, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("CancelAuthentication", "s", "",
                  on_cancel_authentication, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_VTABLE_END
};

static void drain_done_requests(bridge_polkit_mgr_t *mgr) {
    for (;;) {
        pthread_mutex_lock(&mgr->lock);
        polkit_req_t *req = mgr->done_head;
        if (req) {
            mgr->done_head = req->next;
            if (!mgr->done_head) mgr->done_tail = NULL;
            req->next = NULL;
        }
        pthread_mutex_unlock(&mgr->lock);
        if (!req) break;

        if (req->dbus_msg && !req->reply_sent) {
            if (req->authorized) {
                (void)sd_bus_reply_method_return(req->dbus_msg, "");
            } else {
                (void)sd_bus_reply_method_errorf(req->dbus_msg, POLKIT_ERR_CANCELLED,
                                                 "Authentication cancelled");
            }
            req->reply_sent = true;
        } else if (req->relay_client_id != 0 && !req->reply_sent) {
            char line[256];
            snprintf(line, sizeof(line),
                     "{\"event\":\"polkit_relay_done\",\"id\":%lld,\"requestId\":%llu,\"authorized\":%s}",
                     (long long)req->relay_req_id,
                     (unsigned long long)req->request_id,
                     req->authorized ? "true" : "false");
            bridge_send_to_client_id(mgr->ctx, req->relay_client_id, line);
            req->reply_sent = true;
        }

        if (req->dbus_msg) {
            sd_bus_message_unref(req->dbus_msg);
            req->dbus_msg = NULL;
        }
        explicit_bzero(req->cookie, sizeof(req->cookie));
        free(req);
    }
}

/* =========================================================================
 * Polkit Authority Registration & Session Tracking (polkit_thread)
 * ========================================================================= */
static void polkit_unregister(bridge_polkit_mgr_t *mgr) {
    if (!mgr || !mgr->bus || !mgr->registered || !mgr->reg_session_id[0]) return;
    sd_bus_message *m = NULL;
    sd_bus_message *reply = NULL;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    if (sd_bus_message_new_method_call(mgr->bus, &m, POLKIT_SVC, POLKIT_AUTH_PATH,
                                       POLKIT_AUTH_IF, "UnregisterAuthenticationAgent") >= 0) {
        if (sd_bus_message_open_container(m, 'r', "sa{sv}") >= 0 &&
            sd_bus_message_append(m, "s", "unix-session") >= 0 &&
            sd_bus_message_open_container(m, 'a', "{sv}") >= 0 &&
            sd_bus_message_open_container(m, 'e', "sv") >= 0 &&
            sd_bus_message_append(m, "s", "session-id") >= 0 &&
            sd_bus_message_append(m, "v", "s", mgr->reg_session_id) >= 0 &&
            sd_bus_message_close_container(m) >= 0 &&
            sd_bus_message_close_container(m) >= 0 &&
            sd_bus_message_close_container(m) >= 0 &&
            sd_bus_message_append(m, "s", POLKIT_AGENT_OBJ_PATH) >= 0) {
            (void)sd_bus_call(mgr->bus, m, 2000000ULL, &err, &reply);
        }
    }
    sd_bus_message_unref(m);
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    mgr->registered = false;
    mgr->reg_session_id[0] = '\0';
}

static bool polkit_register_for_session(sd_bus *bus, const char *sid,
                                        const char *locale, bool fallback,
                                        const char *obj_path) {
    if (!bus || !sid || !sid[0]) return false;
    sd_bus_message *m = NULL;
    sd_bus_message *reply = NULL;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    bool ok = false;

    if (sd_bus_message_new_method_call(bus, &m, POLKIT_SVC, POLKIT_AUTH_PATH,
                                       POLKIT_AUTH_IF, "RegisterAuthenticationAgentWithOptions") >= 0) {
        int fb = fallback ? 1 : 0;
        if (sd_bus_message_open_container(m, 'r', "sa{sv}") >= 0 &&
            sd_bus_message_append(m, "s", "unix-session") >= 0 &&
            sd_bus_message_open_container(m, 'a', "{sv}") >= 0 &&
            sd_bus_message_open_container(m, 'e', "sv") >= 0 &&
            sd_bus_message_append(m, "s", "session-id") >= 0 &&
            sd_bus_message_append(m, "v", "s", sid) >= 0 &&
            sd_bus_message_close_container(m) >= 0 &&
            sd_bus_message_close_container(m) >= 0 &&
            sd_bus_message_close_container(m) >= 0 &&
            sd_bus_message_append(m, "s", locale && locale[0] ? locale : "en_US.UTF-8") >= 0 &&
            sd_bus_message_append(m, "s", obj_path) >= 0 &&
            sd_bus_message_open_container(m, 'a', "{sv}") >= 0 &&
            sd_bus_message_open_container(m, 'e', "sv") >= 0 &&
            sd_bus_message_append(m, "s", "fallback") >= 0 &&
            sd_bus_message_append(m, "v", "b", fb) >= 0 &&
            sd_bus_message_close_container(m) >= 0 &&
            sd_bus_message_close_container(m) >= 0) {
            int r = sd_bus_call(bus, m, 3000000ULL, &err, &reply);
            if (r >= 0) {
                ok = true;
            } else {
                fprintf(stderr, "[robot-linux-bridge] polkit RegisterAuthenticationAgent(sid=%s, fb=%d) failed: %s (%s)\n",
                        sid, fb, err.name ? err.name : "", err.message ? err.message : strerror(-r));
            }
        }
    }
    sd_bus_message_unref(m);
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    return ok;
}

static void polkit_reconcile_registration(bridge_polkit_mgr_t *mgr, bool force) {
    if (!mgr || !mgr->bus) return;

    char *sid = NULL;
    if (sd_pid_get_session(getpid(), &sid) < 0 || !sid || !sid[0]) {
        free(sid);
        sid = NULL;
        (void)sd_uid_get_display(getuid(), &sid);
    }

    char locale[64];
    resolve_current_locale(locale, sizeof(locale));

    if (!sid || !sid[0]) {
        if (mgr->registered) {
            polkit_unregister(mgr);
        }
        free(sid);
        return;
    }

    bool fallback = (sd_session_is_remote(sid) > 0);
    if (!force && mgr->registered &&
        strcmp(mgr->reg_session_id, sid) == 0 &&
        strcmp(mgr->reg_locale, locale) == 0 &&
        mgr->reg_fallback == fallback) {
        free(sid);
        return;
    }

    if (mgr->registered) {
        polkit_unregister(mgr);
    }

    if (polkit_register_for_session(mgr->bus, sid, locale, fallback, POLKIT_AGENT_OBJ_PATH)) {
        mgr->registered = true;
        snprintf(mgr->reg_session_id, sizeof(mgr->reg_session_id), "%s", sid);
        snprintf(mgr->reg_locale, sizeof(mgr->reg_locale), "%s", locale);
        mgr->reg_fallback = fallback;
        fprintf(stderr, "[robot-linux-bridge] registered Polkit agent (session=%s locale=%s fallback=%s)\n",
                mgr->reg_session_id, mgr->reg_locale, fallback ? "true" : "false");
    }
    free(sid);
}

static int on_polkit_name_owner_changed(sd_bus_message *m, void *userdata, sd_bus_error *ret_err) {
    (void)ret_err;
    bridge_polkit_mgr_t *mgr = userdata;
    const char *name = NULL, *old_owner = NULL, *new_owner = NULL;
    if (sd_bus_message_read(m, "sss", &name, &old_owner, &new_owner) >= 0) {
        if (new_owner && new_owner[0]) {
            mgr->registered = false;
            polkit_reconcile_registration(mgr, true);
        } else {
            mgr->registered = false;
        }
    }
    return 0;
}

static int on_login1_session_event(sd_bus_message *m, void *userdata, sd_bus_error *ret_err) {
    (void)m;
    (void)ret_err;
    bridge_polkit_mgr_t *mgr = userdata;
    polkit_reconcile_registration(mgr, false);
    return 0;
}

static void *polkit_thread_main(void *arg) {
    bridge_polkit_mgr_t *mgr = arg;
    bridge_ctx_t *ctx = mgr->ctx;

    if (sd_bus_open_system(&mgr->bus) < 0) {
        fprintf(stderr, "[robot-linux-bridge] polkit_thread: sd_bus_open_system failed\n");
        mgr->bus = NULL;
        return NULL;
    }

    if (sd_bus_add_object_vtable(mgr->bus, &mgr->vtable_slot,
                                 POLKIT_AGENT_OBJ_PATH, POLKIT_AGENT_IF,
                                 kPolkitAgentVtable, mgr) < 0) {
        fprintf(stderr, "[robot-linux-bridge] polkit_thread: add_object_vtable failed\n");
        sd_bus_flush_close_unref(mgr->bus);
        mgr->bus = NULL;
        return NULL;
    }

    sd_bus_add_match(mgr->bus, &mgr->name_owner_slot,
                     "type='signal',sender='org.freedesktop.DBus',"
                     "interface='org.freedesktop.DBus',member='NameOwnerChanged',"
                     "arg0='" POLKIT_SVC "'",
                     on_polkit_name_owner_changed, mgr);
    sd_bus_add_match(mgr->bus, &mgr->login_new_slot,
                     "type='signal',interface='org.freedesktop.login1.Manager',member='SessionNew'",
                     on_login1_session_event, mgr);
    sd_bus_add_match(mgr->bus, &mgr->login_rem_slot,
                     "type='signal',interface='org.freedesktop.login1.Manager',member='SessionRemoved'",
                     on_login1_session_event, mgr);
    sd_bus_add_match(mgr->bus, &mgr->login_user_slot,
                     "type='signal',interface='org.freedesktop.DBus.Properties',"
                     "member='PropertiesChanged',arg0='org.freedesktop.login1.User'",
                     on_login1_session_event, mgr);

    polkit_reconcile_registration(mgr, true);
    int64_t last_reconcile_ms = polkit_mono_ms();

    while (!ctx->stop_requested) {
        drain_done_requests(mgr);

        pthread_mutex_lock(&mgr->lock);
        bool need_rereg = mgr->reregister_needed;
        mgr->reregister_needed = false;
        pthread_mutex_unlock(&mgr->lock);
        if (need_rereg) {
            polkit_reconcile_registration(mgr, true);
            last_reconcile_ms = polkit_mono_ms();
        } else {
            int64_t now = polkit_mono_ms();
            if ((!mgr->registered && now - last_reconcile_ms >= 5000LL) ||
                (now - last_reconcile_ms >= 30000LL)) {
                polkit_reconcile_registration(mgr, false);
                last_reconcile_ms = now;
            }
        }

        int r;
        do {
            r = sd_bus_process(mgr->bus, NULL);
        } while (r > 0 && !ctx->stop_requested);
        if (ctx->stop_requested) break;

        struct pollfd pfds[2];
        int nfds = 0;
        pfds[nfds].fd = mgr->wake_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;

        int bfd = sd_bus_get_fd(mgr->bus);
        if (bfd >= 0) {
            pfds[nfds].fd = bfd;
            pfds[nfds].events = (short)sd_bus_get_events(mgr->bus);
            pfds[nfds].revents = 0;
            nfds++;
        }

        int pr = poll(pfds, (nfds_t)nfds, 500);
        if (pr > 0 && (pfds[0].revents & POLLIN)) {
            uint64_t val = 0;
            ssize_t rd = read(mgr->wake_fd, &val, sizeof(val));
            (void)rd;
        }
    }

    /* Cancel any pending requests cleanly on shutdown */
    pthread_mutex_lock(&mgr->lock);
    while (mgr->active) {
        resolve_request_locked(mgr, mgr->active, false, "", "shutdown");
    }
    while (mgr->queue_head) {
        resolve_request_locked(mgr, mgr->queue_head, false, "", "shutdown");
    }
    pthread_mutex_unlock(&mgr->lock);
    drain_done_requests(mgr);

    polkit_unregister(mgr);
    mgr->name_owner_slot = sd_bus_slot_unref(mgr->name_owner_slot);
    mgr->login_new_slot = sd_bus_slot_unref(mgr->login_new_slot);
    mgr->login_rem_slot = sd_bus_slot_unref(mgr->login_rem_slot);
    mgr->login_user_slot = sd_bus_slot_unref(mgr->login_user_slot);
    mgr->vtable_slot = sd_bus_slot_unref(mgr->vtable_slot);
    sd_bus_flush_close_unref(mgr->bus);
    mgr->bus = NULL;
    return NULL;
}

/* =========================================================================
 * Public Lifecycle API (called from main.c / bridge_sys.c / bridge_auth.c)
 * ========================================================================= */
bool bridge_polkit_init(bridge_ctx_t *ctx) {
    if (!ctx) return false;
    bridge_polkit_mgr_t *mgr = calloc(1, sizeof(*mgr));
    if (!mgr) return false;
    mgr->ctx = ctx;
    pthread_mutex_init(&mgr->lock, NULL);
    mgr->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (mgr->wake_fd < 0) {
        pthread_mutex_destroy(&mgr->lock);
        free(mgr);
        return false;
    }

    ctx->polkit_mgr = mgr;
    if (pthread_create(&mgr->thread, NULL, polkit_thread_main, mgr) == 0) {
        mgr->running = true;
    } else {
        close(mgr->wake_fd);
        pthread_mutex_destroy(&mgr->lock);
        free(mgr);
        ctx->polkit_mgr = NULL;
        return false;
    }
    return true;
}

void bridge_polkit_shutdown(bridge_ctx_t *ctx) {
    if (!ctx || !ctx->polkit_mgr) return;
    bridge_polkit_mgr_t *mgr = ctx->polkit_mgr;
    polkit_wake(mgr);
    if (mgr->running) {
        pthread_join(mgr->thread, NULL);
        mgr->running = false;
    }
    if (mgr->wake_fd >= 0) {
        close(mgr->wake_fd);
        mgr->wake_fd = -1;
    }
    pthread_mutex_destroy(&mgr->lock);
    free(mgr);
    ctx->polkit_mgr = NULL;
}

void bridge_polkit_notify_locale_changed(bridge_ctx_t *ctx) {
    if (!ctx || !ctx->polkit_mgr) return;
    bridge_polkit_mgr_t *mgr = ctx->polkit_mgr;
    pthread_mutex_lock(&mgr->lock);
    mgr->reregister_needed = true;
    pthread_mutex_unlock(&mgr->lock);
    polkit_wake(mgr);
}

void bridge_polkit_on_subscribe(bridge_ctx_t *ctx, bridge_client_t *c) {
    if (!ctx || !ctx->polkit_mgr || !c) return;
    bridge_polkit_mgr_t *mgr = ctx->polkit_mgr;
    char *ev_json = NULL;
    pthread_mutex_lock(&mgr->lock);
    if (mgr->active && !mgr->active->resolved) {
        ev_json = build_polkit_request_event_json(mgr->active);
    }
    pthread_mutex_unlock(&mgr->lock);
    if (ev_json) {
        bridge_client_send_line(c, ev_json);
        free(ev_json);
    }
}

void bridge_polkit_on_client_disconnect(bridge_ctx_t *ctx, uint64_t client_id) {
    if (!ctx || !ctx->polkit_mgr || client_id == 0) return;
    bridge_polkit_mgr_t *mgr = ctx->polkit_mgr;

    uint64_t cancelled_ids[16];
    int cancelled_count = 0;

    pthread_mutex_lock(&mgr->lock);
    if (mgr->active && mgr->active->relay_client_id == client_id && !mgr->active->resolved) {
        if (cancelled_count < 16) cancelled_ids[cancelled_count++] = mgr->active->request_id;
        resolve_request_locked(mgr, mgr->active, false, "", "polkitd");
    }
    polkit_req_t *it = mgr->queue_head;
    while (it) {
        polkit_req_t *next = it->next;
        if (it->relay_client_id == client_id && !it->resolved) {
            if (cancelled_count < 16) cancelled_ids[cancelled_count++] = it->request_id;
            resolve_request_locked(mgr, it, false, "", "polkitd");
        }
        it = next;
    }
    pthread_mutex_unlock(&mgr->lock);

    for (int i = 0; i < cancelled_count; i++) {
        broadcast_auth_cancelled(ctx, cancelled_ids[i], "polkitd");
    }
    if (cancelled_count > 0) {
        activate_next_if_ready(mgr);
    }
}

/* =========================================================================
 * auth.sock Command Dispatcher for polkit_* Commands
 * ========================================================================= */
bool bridge_polkit_handle(bridge_ctx_t *ctx, bridge_client_t *c, int64_t id,
                          const char *cmd, const char *req_json) {
    if (!cmd || strncmp(cmd, "polkit_", 7) != 0) return false;
    bridge_polkit_mgr_t *mgr = ctx ? ctx->polkit_mgr : NULL;
    if (!mgr) {
        bridge_client_send_err(c, id, "polkit_unavailable");
        return true;
    }

    if (strcmp(cmd, "polkit_get_active") == 0) {
        sbuf_t sb;
        sbuf_init(&sb, 1024);
        pthread_mutex_lock(&mgr->lock);
        if (mgr->active && !mgr->active->resolved) {
            sbuf_append(&sb, "\"active\":true,\"request\":{");
            append_request_fields_json(&sb, mgr->active);
            sbuf_append_char(&sb, '}');
        } else {
            sbuf_append(&sb, "\"active\":false");
        }
        pthread_mutex_unlock(&mgr->lock);
        bridge_client_send_ok(c, id, sb.data);
        sbuf_free(&sb);
        return true;
    }

    if (strcmp(cmd, "polkit_auth_password") == 0) {
        int64_t req_id_i = 0;
        char req_user[64] = {0};
        char password[512] = {0};
        if (!json_get_int64(req_json, "requestId", &req_id_i) || req_id_i <= 0 ||
            !json_get_string(req_json, "password", password, sizeof(password))) {
            explicit_bzero(password, sizeof(password));
            bridge_client_send_err(c, id, "missing requestId or password");
            return true;
        }
        json_get_string(req_json, "user", req_user, sizeof(req_user));

        uint64_t req_id = (uint64_t)req_id_i;
        char user[64] = {0};
        char cookie[512] = {0};
        bool need_temp_fp_claim = false;
        const char *pre_err = NULL;

        pthread_mutex_lock(&mgr->lock);
        polkit_req_t *active = mgr->active;
        if (!active || active->request_id != req_id || active->resolved) {
            pre_err = "request_not_active";
        } else if (active->pw_in_progress) {
            pre_err = "auth_in_progress";
        } else {
            int chosen = active->selected_idx;
            if (req_user[0]) {
                chosen = -1;
                for (int i = 0; i < active->identity_count; i++) {
                    if (strcmp(active->identities[i].username, req_user) == 0) {
                        chosen = i;
                        break;
                    }
                }
            }
            if (chosen < 0 || chosen >= active->identity_count) {
                pre_err = "invalid_identity";
            } else {
                active->selected_idx = chosen;
                active->pw_in_progress = true;
                snprintf(user, sizeof(user), "%s", active->identities[chosen].username);
                snprintf(cookie, sizeof(cookie), "%s", active->cookie);
                need_temp_fp_claim = active->identities[chosen].has_fingerprint;
            }
        }
        pthread_mutex_unlock(&mgr->lock);

        if (pre_err) {
            explicit_bzero(password, sizeof(password));
            explicit_bzero(cookie, sizeof(cookie));
            bridge_client_send_err(c, id, pre_err);
            return true;
        }

        char helper_err[256] = {0};
        bool auth_ok = run_password_helper(mgr, req_id, user, cookie, password,
                                           need_temp_fp_claim, helper_err, sizeof(helper_err));
        explicit_bzero(password, sizeof(password));
        explicit_bzero(cookie, sizeof(cookie));

        bool won = false;
        pthread_mutex_lock(&mgr->lock);
        if (mgr->active && mgr->active->request_id == req_id) {
            mgr->active->pw_in_progress = false;
            if (auth_ok && !mgr->active->resolved) {
                resolve_request_locked(mgr, mgr->active, true, "password", "");
                won = true;
            }
        }
        pthread_mutex_unlock(&mgr->lock);

        if (auth_ok) {
            bridge_client_send_ok(c, id, "\"authorized\":true");
            if (won) {
                broadcast_auth_result(ctx, req_id, true, "password");
                activate_next_if_ready(mgr);
            }
        } else {
            sbuf_t sb;
            sbuf_init(&sb, 320);
            sbuf_append(&sb, "\"authorized\":false,\"error\":");
            sbuf_append_json_str(&sb, helper_err[0] ? helper_err : "authentication_failed");
            bridge_client_send_ok(c, id, sb.data);
            sbuf_free(&sb);
        }
        return true;
    }

    if (strcmp(cmd, "polkit_auth_retry_fp") == 0) {
        int64_t req_id_i = 0;
        if (!json_get_int64(req_json, "requestId", &req_id_i) || req_id_i <= 0) {
            bridge_client_send_err(c, id, "missing requestId");
            return true;
        }
        uint64_t req_id = (uint64_t)req_id_i;
        char fp_state[32] = {0};
        bool fp_avail = false;
        bool ok = false;

        pthread_mutex_lock(&mgr->lock);
        if (mgr->active && mgr->active->request_id == req_id && !mgr->active->resolved) {
            start_primary_helper_locked(mgr, mgr->active);
            fp_avail = mgr->active->fp_available;
            snprintf(fp_state, sizeof(fp_state), "%s", mgr->active->fp_state);
            ok = true;
        }
        pthread_mutex_unlock(&mgr->lock);

        if (!ok) {
            bridge_client_send_err(c, id, "request_not_active");
            return true;
        }
        sbuf_t sb;
        sbuf_init(&sb, 128);
        sbuf_printf(&sb, "\"fpAvailable\":%s,\"fpState\":", fp_avail ? "true" : "false");
        sbuf_append_json_str(&sb, fp_state);
        bridge_client_send_ok(c, id, sb.data);
        sbuf_free(&sb);
        broadcast_fp_status(ctx, req_id, fp_state, "", !fp_avail);
        return true;
    }

    if (strcmp(cmd, "polkit_select_user") == 0) {
        int64_t req_id_i = 0;
        char req_user[64] = {0};
        if (!json_get_int64(req_json, "requestId", &req_id_i) || req_id_i <= 0 ||
            !json_get_string(req_json, "user", req_user, sizeof(req_user)) || !req_user[0]) {
            bridge_client_send_err(c, id, "missing requestId or user");
            return true;
        }
        uint64_t req_id = (uint64_t)req_id_i;
        char fp_state[32] = {0};
        bool fp_avail = false;
        const char *err_str = NULL;

        pthread_mutex_lock(&mgr->lock);
        if (!mgr->active || mgr->active->request_id != req_id || mgr->active->resolved) {
            err_str = "request_not_active";
        } else {
            int found = -1;
            for (int i = 0; i < mgr->active->identity_count; i++) {
                if (strcmp(mgr->active->identities[i].username, req_user) == 0) {
                    found = i;
                    break;
                }
            }
            if (found < 0) {
                err_str = "invalid_identity";
            } else {
                mgr->active->selected_idx = found;
                start_primary_helper_locked(mgr, mgr->active);
                fp_avail = mgr->active->fp_available;
                snprintf(fp_state, sizeof(fp_state), "%s", mgr->active->fp_state);
            }
        }
        pthread_mutex_unlock(&mgr->lock);

        if (err_str) {
            bridge_client_send_err(c, id, err_str);
            return true;
        }
        sbuf_t sb;
        sbuf_init(&sb, 160);
        sbuf_append(&sb, "\"user\":");
        sbuf_append_json_str(&sb, req_user);
        sbuf_printf(&sb, ",\"fpAvailable\":%s,\"fpState\":", fp_avail ? "true" : "false");
        sbuf_append_json_str(&sb, fp_state);
        bridge_client_send_ok(c, id, sb.data);
        sbuf_free(&sb);
        broadcast_fp_status(ctx, req_id, fp_state, "", false);
        return true;
    }

    if (strcmp(cmd, "polkit_auth_cancel") == 0) {
        int64_t req_id_i = 0;
        json_get_int64(req_json, "requestId", &req_id_i);
        uint64_t cancelled_id = 0;

        pthread_mutex_lock(&mgr->lock);
        if (mgr->active && !mgr->active->resolved &&
            (req_id_i <= 0 || mgr->active->request_id == (uint64_t)req_id_i)) {
            cancelled_id = mgr->active->request_id;
            resolve_request_locked(mgr, mgr->active, false, "", "user");
        }
        pthread_mutex_unlock(&mgr->lock);

        bridge_client_send_ok(c, id, NULL);
        if (cancelled_id != 0) {
            broadcast_auth_cancelled(ctx, cancelled_id, "user");
            activate_next_if_ready(mgr);
        }
        return true;
    }

    /* Internal relay commands from `robot-linux-bridge --polkit-session-relay` */
    if (strcmp(cmd, "polkit_relay_begin") == 0) {
        if (c->peer_uid != getuid()) {
            bridge_client_send_err(c, id, "forbidden");
            return true;
        }
        polkit_req_t *req = calloc(1, sizeof(*req));
        if (!req) {
            bridge_client_send_err(c, id, "oom");
            return true;
        }
        json_get_string(req_json, "actionId", req->action_id, sizeof(req->action_id));
        json_get_string(req_json, "message", req->message, sizeof(req->message));
        json_get_string(req_json, "iconName", req->icon_name, sizeof(req->icon_name));
        json_get_string(req_json, "cookie", req->cookie, sizeof(req->cookie));
        if (!req->cookie[0]) {
            free(req);
            bridge_client_send_err(c, id, "missing cookie");
            return true;
        }

        const char *det_obj = json_obj_find_val(req_json, "details");
        if (det_obj && *det_obj == '{') {
            char **keys = NULL, **vals = NULL;
            int n = json_parse_string_map(det_obj, &keys, &vals, POLKIT_MAX_DETAILS);
            for (int i = 0; i < n; i++) {
                snprintf(req->details[req->detail_count].key,
                         sizeof(req->details[0].key), "%s", keys[i]);
                snprintf(req->details[req->detail_count].val,
                         sizeof(req->details[0].val), "%s", vals[i]);
                req->detail_count++;
                free(keys[i]);
                free(vals[i]);
            }
            free(keys);
            free(vals);
        }

        const char *uids_arr = json_obj_find_val(req_json, "uids");
        if (uids_arr && *uids_arr == '[') {
            const char *p = uids_arr + 1;
            while (*p && req->identity_count < POLKIT_MAX_IDENTITIES) {
                p = json_skip_ws(p);
                if (!*p || *p == ']') break;
                if (*p == ',') { p++; continue; }
                char *end = NULL;
                unsigned long u = strtoul(p, &end, 10);
                if (end == p) {
                    p = json_skip_value(p);
                    continue;
                }
                polkit_identity_t *ident = &req->identities[req->identity_count++];
                snprintf(ident->kind, sizeof(ident->kind), "unix-user");
                ident->uid = (uint32_t)u;
                p = end;
            }
        }

        req->relay_client_id = c->client_id;
        req->relay_req_id = id;
        uint64_t rid = enqueue_polkit_request(mgr, req);

        char extra[64];
        snprintf(extra, sizeof(extra), "\"requestId\":%llu", (unsigned long long)rid);
        bridge_client_send_ok(c, id, extra);
        return true;
    }

    if (strcmp(cmd, "polkit_relay_cancel") == 0) {
        if (c->peer_uid != getuid()) {
            bridge_client_send_err(c, id, "forbidden");
            return true;
        }
        char cookie[512] = {0};
        json_get_string(req_json, "cookie", cookie, sizeof(cookie));
        uint64_t cancelled_id = 0;

        if (cookie[0]) {
            pthread_mutex_lock(&mgr->lock);
            polkit_req_t *target = NULL;
            if (mgr->active && strcmp(mgr->active->cookie, cookie) == 0) {
                target = mgr->active;
            } else {
                for (polkit_req_t *it = mgr->queue_head; it; it = it->next) {
                    if (strcmp(it->cookie, cookie) == 0) {
                        target = it;
                        break;
                    }
                }
            }
            if (target && !target->resolved) {
                cancelled_id = target->request_id;
                resolve_request_locked(mgr, target, false, "", "polkitd");
            }
            pthread_mutex_unlock(&mgr->lock);
        }
        explicit_bzero(cookie, sizeof(cookie));

        bridge_client_send_ok(c, id, NULL);
        if (cancelled_id != 0) {
            broadcast_auth_cancelled(ctx, cancelled_id, "polkitd");
            activate_next_if_ready(mgr);
        }
        return true;
    }

    return false;
}

/* =========================================================================
 * Session-Scoped Polkit Relay (`robot-linux-bridge --polkit-session-relay`)
 *
 * Launched inside robot-waydroid-session (the physical Wayland session scope)
 * so that if logind's sd_uid_get_display(uid) differs from the Wayland session
 * (e.g., when greetd restarts a greeter-class session while SSH is connected),
 * Polkit requests inside the Wayland session STILL reach robot-linux-bridge.
 * When sd_uid_get_display(uid) matches our own session, this relay stays idle
 * and lets robot-linux-bridge own registration directly.
 * ========================================================================= */
typedef struct relay_pending {
    int64_t rpc_id;
    char cookie[512];
    sd_bus_message *dbus_msg;
    struct relay_pending *next;
} relay_pending_t;

typedef struct polkit_relay_ctx {
    volatile bool stop;
    char auth_sock_path[320];
    char my_sid[64];
    sd_bus *bus;
    bool registered;
    char reg_locale[64];
    int auth_fd;
    int64_t next_rpc_id;
    relay_pending_t *pending;
} polkit_relay_ctx_t;

static polkit_relay_ctx_t *g_relay = NULL;

static void on_relay_term(int sig) {
    (void)sig;
    if (g_relay) g_relay->stop = true;
}

static int relay_ensure_auth_sock(polkit_relay_ctx_t *rc) {
    if (rc->auth_fd >= 0) return rc->auth_fd;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    size_t path_len = strlen(rc->auth_sock_path);
    if (path_len >= sizeof(addr.sun_path)) {
        close(fd);
        return -1;
    }
    memcpy(addr.sun_path, rc->auth_sock_path, path_len + 1);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    rc->auth_fd = fd;
    return fd;
}

static void relay_cancel_all_pending(polkit_relay_ctx_t *rc) {
    while (rc->pending) {
        relay_pending_t *p = rc->pending;
        rc->pending = p->next;
        if (p->dbus_msg) {
            (void)sd_bus_reply_method_errorf(p->dbus_msg, POLKIT_ERR_CANCELLED,
                                             "Authentication cancelled");
            sd_bus_message_unref(p->dbus_msg);
        }
        explicit_bzero(p->cookie, sizeof(p->cookie));
        free(p);
    }
}

static int on_relay_begin_auth(sd_bus_message *m, void *userdata, sd_bus_error *ret_err) {
    (void)ret_err;
    polkit_relay_ctx_t *rc = userdata;
    polkit_req_t tmp;
    memset(&tmp, 0, sizeof(tmp));
    if (parse_begin_auth_dbus_msg(m, &tmp) < 0 || !tmp.cookie[0]) {
        return sd_bus_reply_method_errorf(m, POLKIT_ERR_FAILED, "Invalid BeginAuthentication");
    }

    int fd = relay_ensure_auth_sock(rc);
    if (fd < 0) {
        explicit_bzero(tmp.cookie, sizeof(tmp.cookie));
        return sd_bus_reply_method_errorf(m, POLKIT_ERR_FAILED, "Bridge auth.sock unavailable");
    }

    int64_t rpc_id = ++rc->next_rpc_id;
    sbuf_t sb;
    sbuf_init(&sb, 1024);
    sbuf_printf(&sb, "{\"id\":%lld,\"cmd\":\"polkit_relay_begin\",\"actionId\":", (long long)rpc_id);
    sbuf_append_json_str(&sb, tmp.action_id);
    sbuf_append(&sb, ",\"message\":");
    sbuf_append_json_str(&sb, tmp.message);
    sbuf_append(&sb, ",\"iconName\":");
    sbuf_append_json_str(&sb, tmp.icon_name);
    sbuf_append(&sb, ",\"cookie\":");
    sbuf_append_json_str(&sb, tmp.cookie);
    sbuf_append(&sb, ",\"details\":{");
    for (int i = 0; i < tmp.detail_count; i++) {
        if (i > 0) sbuf_append_char(&sb, ',');
        sbuf_append_json_str(&sb, tmp.details[i].key);
        sbuf_append_char(&sb, ':');
        sbuf_append_json_str(&sb, tmp.details[i].val);
    }
    sbuf_append(&sb, "},\"uids\":[");
    for (int i = 0; i < tmp.identity_count; i++) {
        if (i > 0) sbuf_append_char(&sb, ',');
        sbuf_printf(&sb, "%u", tmp.identities[i].uid);
    }
    sbuf_append(&sb, "]}\n");

    bool sent = send_all_fd(fd, sb.data, sb.len);
    explicit_bzero(sb.data, sb.len);
    sbuf_free(&sb);

    if (!sent) {
        close(rc->auth_fd);
        rc->auth_fd = -1;
        explicit_bzero(tmp.cookie, sizeof(tmp.cookie));
        return sd_bus_reply_method_errorf(m, POLKIT_ERR_FAILED, "Bridge relay send failed");
    }

    relay_pending_t *p = calloc(1, sizeof(*p));
    if (!p) {
        explicit_bzero(tmp.cookie, sizeof(tmp.cookie));
        return sd_bus_reply_method_errorf(m, POLKIT_ERR_FAILED, "Out of memory");
    }
    p->rpc_id = rpc_id;
    snprintf(p->cookie, sizeof(p->cookie), "%s", tmp.cookie);
    p->dbus_msg = sd_bus_message_ref(m);
    p->next = rc->pending;
    rc->pending = p;
    explicit_bzero(tmp.cookie, sizeof(tmp.cookie));
    return 1;
}

static int on_relay_cancel_auth(sd_bus_message *m, void *userdata, sd_bus_error *ret_err) {
    (void)ret_err;
    polkit_relay_ctx_t *rc = userdata;
    const char *cookie = NULL;
    if (sd_bus_message_read(m, "s", &cookie) >= 0 && cookie && cookie[0] && rc->auth_fd >= 0) {
        sbuf_t sb;
        sbuf_init(&sb, 640);
        sbuf_printf(&sb, "{\"id\":%lld,\"cmd\":\"polkit_relay_cancel\",\"cookie\":",
                    (long long)(++rc->next_rpc_id));
        sbuf_append_json_str(&sb, cookie);
        sbuf_append(&sb, "}\n");
        (void)send_all_fd(rc->auth_fd, sb.data, sb.len);
        explicit_bzero(sb.data, sb.len);
        sbuf_free(&sb);
    }
    return sd_bus_reply_method_return(m, "");
}

static const sd_bus_vtable kRelayVtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("BeginAuthentication", "sssa{ss}sa(sa{sv})", "",
                  on_relay_begin_auth, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("CancelAuthentication", "s", "",
                  on_relay_cancel_auth, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_VTABLE_END
};

static void relay_unregister(polkit_relay_ctx_t *rc) {
    if (!rc || !rc->bus || !rc->registered) return;
    sd_bus_message *m = NULL;
    sd_bus_message *reply = NULL;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    if (sd_bus_message_new_method_call(rc->bus, &m, POLKIT_SVC, POLKIT_AUTH_PATH,
                                       POLKIT_AUTH_IF, "UnregisterAuthenticationAgent") >= 0) {
        if (sd_bus_message_open_container(m, 'r', "sa{sv}") >= 0 &&
            sd_bus_message_append(m, "s", "unix-session") >= 0 &&
            sd_bus_message_open_container(m, 'a', "{sv}") >= 0 &&
            sd_bus_message_open_container(m, 'e', "sv") >= 0 &&
            sd_bus_message_append(m, "s", "session-id") >= 0 &&
            sd_bus_message_append(m, "v", "s", rc->my_sid) >= 0 &&
            sd_bus_message_close_container(m) >= 0 &&
            sd_bus_message_close_container(m) >= 0 &&
            sd_bus_message_close_container(m) >= 0 &&
            sd_bus_message_append(m, "s", POLKIT_AGENT_OBJ_PATH) >= 0) {
            (void)sd_bus_call(rc->bus, m, 2000000ULL, &err, &reply);
        }
    }
    sd_bus_message_unref(m);
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    rc->registered = false;
}

static void relay_reconcile(polkit_relay_ctx_t *rc, bool force) {
    char *disp = NULL;
    (void)sd_uid_get_display(getuid(), &disp);
    bool main_bridge_covers_us = (disp && disp[0] && strcmp(disp, rc->my_sid) == 0);
    free(disp);

    if (main_bridge_covers_us) {
        if (rc->registered) {
            relay_unregister(rc);
        }
        return;
    }

    char locale[64];
    resolve_current_locale(locale, sizeof(locale));
    if (!force && rc->registered && strcmp(rc->reg_locale, locale) == 0) {
        return;
    }
    if (rc->registered) {
        relay_unregister(rc);
    }
    if (polkit_register_for_session(rc->bus, rc->my_sid, locale, false, POLKIT_AGENT_OBJ_PATH)) {
        rc->registered = true;
        snprintf(rc->reg_locale, sizeof(rc->reg_locale), "%s", locale);
        fprintf(stderr, "[robot-linux-bridge] session relay registered Polkit agent (session=%s locale=%s)\n",
                rc->my_sid, rc->reg_locale);
    }
}

static int on_relay_login_change(sd_bus_message *m, void *userdata, sd_bus_error *ret_err) {
    (void)m;
    (void)ret_err;
    relay_reconcile((polkit_relay_ctx_t *)userdata, false);
    return 0;
}

static int on_relay_polkit_owner(sd_bus_message *m, void *userdata, sd_bus_error *ret_err) {
    (void)ret_err;
    polkit_relay_ctx_t *rc = userdata;
    const char *name = NULL, *old_o = NULL, *new_o = NULL;
    if (sd_bus_message_read(m, "sss", &name, &old_o, &new_o) >= 0) {
        rc->registered = false;
        if (new_o && new_o[0]) relay_reconcile(rc, true);
    }
    return 0;
}

static void relay_handle_auth_line(polkit_relay_ctx_t *rc, const char *line) {
    char ev[64] = {0};
    if (!json_get_string(line, "event", ev, sizeof(ev)) || strcmp(ev, "polkit_relay_done") != 0) {
        return;
    }
    int64_t rpc_id = 0;
    bool authorized = false;
    json_get_int64(line, "id", &rpc_id);
    json_get_bool(line, "authorized", &authorized);

    relay_pending_t *prev = NULL, *cur = rc->pending;
    while (cur) {
        if (cur->rpc_id == rpc_id) {
            if (prev) prev->next = cur->next;
            else rc->pending = cur->next;
            if (cur->dbus_msg) {
                if (authorized) {
                    (void)sd_bus_reply_method_return(cur->dbus_msg, "");
                } else {
                    (void)sd_bus_reply_method_errorf(cur->dbus_msg, POLKIT_ERR_CANCELLED,
                                                     "Authentication cancelled");
                }
                sd_bus_message_unref(cur->dbus_msg);
            }
            explicit_bzero(cur->cookie, sizeof(cur->cookie));
            free(cur);
            break;
        }
        prev = cur;
        cur = cur->next;
    }
}

int bridge_polkit_run_session_relay(const char *socket_dir) {
    char *sid = NULL;
    if (sd_pid_get_session(getpid(), &sid) < 0 || !sid || !sid[0]) {
        free(sid);
        return 0;
    }

    polkit_relay_ctx_t rc;
    memset(&rc, 0, sizeof(rc));
    rc.auth_fd = -1;
    snprintf(rc.my_sid, sizeof(rc.my_sid), "%s", sid);
    free(sid);
    snprintf(rc.auth_sock_path, sizeof(rc.auth_sock_path), "%s/auth.sock",
             (socket_dir && socket_dir[0]) ? socket_dir : "/run/robot-bridge");

    g_relay = &rc;
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_relay_term;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    if (sd_bus_open_system(&rc.bus) < 0 || !rc.bus) {
        g_relay = NULL;
        return 1;
    }

    sd_bus_slot *vslot = NULL, *owner_slot = NULL, *lnew_slot = NULL, *lrem_slot = NULL;
    if (sd_bus_add_object_vtable(rc.bus, &vslot, POLKIT_AGENT_OBJ_PATH, POLKIT_AGENT_IF,
                                 kRelayVtable, &rc) < 0) {
        sd_bus_flush_close_unref(rc.bus);
        g_relay = NULL;
        return 1;
    }

    sd_bus_add_match(rc.bus, &owner_slot,
                     "type='signal',sender='org.freedesktop.DBus',"
                     "interface='org.freedesktop.DBus',member='NameOwnerChanged',"
                     "arg0='" POLKIT_SVC "'",
                     on_relay_polkit_owner, &rc);
    sd_bus_add_match(rc.bus, &lnew_slot,
                     "type='signal',interface='org.freedesktop.login1.Manager',member='SessionNew'",
                     on_relay_login_change, &rc);
    sd_bus_add_match(rc.bus, &lrem_slot,
                     "type='signal',interface='org.freedesktop.login1.Manager',member='SessionRemoved'",
                     on_relay_login_change, &rc);

    relay_reconcile(&rc, true);

    char abuf[8192];
    size_t alen = 0;
    int64_t last_check_ms = polkit_mono_ms();

    while (!rc.stop) {
        int r;
        do {
            r = sd_bus_process(rc.bus, NULL);
        } while (r > 0 && !rc.stop);
        if (rc.stop) break;

        int64_t now = polkit_mono_ms();
        if (now - last_check_ms >= 5000LL) {
            relay_reconcile(&rc, false);
            last_check_ms = now;
        }

        struct pollfd pfds[2];
        int nfds = 0;
        int bfd = sd_bus_get_fd(rc.bus);
        if (bfd >= 0) {
            pfds[nfds].fd = bfd;
            pfds[nfds].events = (short)sd_bus_get_events(rc.bus);
            pfds[nfds].revents = 0;
            nfds++;
        }
        int auth_idx = -1;
        if (rc.auth_fd >= 0) {
            auth_idx = nfds;
            pfds[nfds].fd = rc.auth_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }

        int pr = poll(pfds, (nfds_t)nfds, 500);
        if (pr > 0 && auth_idx >= 0 && pfds[auth_idx].revents) {
            if (pfds[auth_idx].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                close(rc.auth_fd);
                rc.auth_fd = -1;
                alen = 0;
                relay_cancel_all_pending(&rc);
            } else if (pfds[auth_idx].revents & POLLIN) {
                ssize_t n = recv(rc.auth_fd, abuf + alen, sizeof(abuf) - 1 - alen, 0);
                if (n <= 0) {
                    close(rc.auth_fd);
                    rc.auth_fd = -1;
                    alen = 0;
                    relay_cancel_all_pending(&rc);
                } else {
                    alen += (size_t)n;
                    abuf[alen] = '\0';
                    char *start = abuf;
                    char *nl = NULL;
                    while ((nl = strchr(start, '\n')) != NULL) {
                        *nl = '\0';
                        if (nl > start && nl[-1] == '\r') nl[-1] = '\0';
                        relay_handle_auth_line(&rc, start);
                        start = nl + 1;
                    }
                    size_t rem = alen - (size_t)(start - abuf);
                    if (rem > 0 && start != abuf) memmove(abuf, start, rem);
                    alen = rem;
                    abuf[alen] = '\0';
                }
            }
        }
    }

    relay_cancel_all_pending(&rc);
    if (rc.auth_fd >= 0) close(rc.auth_fd);
    relay_unregister(&rc);
    sd_bus_slot_unref(owner_slot);
    sd_bus_slot_unref(lnew_slot);
    sd_bus_slot_unref(lrem_slot);
    sd_bus_slot_unref(vslot);
    sd_bus_flush_close_unref(rc.bus);
    g_relay = NULL;
    return 0;
}
