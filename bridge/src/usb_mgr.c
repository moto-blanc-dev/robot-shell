/*
 * robot-usb-mgr — Mainline Linux Shared USB Gadget & OTG Storage Daemon for Waydroid
 *
 * Runs as a privileged root systemd service in host init_net on Motorola Razr Fold (blanc)
 * and coordinates shared USB access between Arch Linux host and LineageOS 23.2 Waydroid:
 *
 * 1. Shared USB Composite Gadget (ConfigFS + FunctionFS):
 *    - Owns /sys/kernel/config/usb_gadget/blanc on UDC (e.g. a600000.usb).
 *    - Always preserves Linux rndis.usb0 (172.16.42.1 SSH/management) across Android mode switches.
 *    - Mounts FunctionFS endpoints at /dev/usb-ffs/{adb,mtp,ptp} (bind-mounted rslave into LXC)
 *      and dynamically composes rndis.usb0 + [acm.usb0] + [ffs.adb] + [ffs.mtp|ffs.ptp].
 *    - Verifies FFS descriptor readiness (/dev/usb-ffs/<fn>/ep1) before UDC rebind and rolls
 *      back atomically to rndis.usb0+acm.usb0 if UDC bind ever fails.
 *    - Toggles host IPv4 NAT + DHCP router/DNS emission on usb0 when Android enables USB tethering.
 *    - Monitors /sys/class/typec/port0 and /sys/class/udc/<udc>/state for Android IUsb Port HAL.
 *
 * 2. Shared USB OTG Storage (Simultaneous Linux + Android Read/Write):
 *    - Sets up /run/robot-usb-storage with MS_SHARED propagation (rslave-mounted into Waydroid LXC).
 *    - Watches NETLINK_KOBJECT_UEVENT for USB block partitions (vfat/exfat/ntfs/ext4/f2fs/btrfs),
 *      mounts with dual-OS RW permissions (uid=1000/hcg, gid=1023/media_rw), creates Linux alias
 *      symlinks under /run/media/hcg/<label>, and broadcasts usb_storage_{added,removed} events so
 *      Android RobotBridgeSyncService registers real vold StubVolumes (Files/MediaProvider/Settings).
 *
 * IPC: NDJSON over AF_UNIX SOCK_STREAM at /run/robot-bridge/usb.sock (SO_PEERCRED uid 0/1000).
 */

#include "bridge.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <linux/netlink.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <systemd/sd-daemon.h>
#include <time.h>
#include <unistd.h>

/* Android android.hardware.usb.gadget.GadgetFunction bitmask */
#define USB_FUNC_NONE   0ULL
#define USB_FUNC_ADB    (1ULL << 0)
#define USB_FUNC_MTP    (1ULL << 2)
#define USB_FUNC_PTP    (1ULL << 4)
#define USB_FUNC_RNDIS  (1ULL << 5)
#define USB_FUNC_NCM    (1ULL << 10)

#define USB_TOPIC_GADGET  (1u << 0)
#define USB_TOPIC_PORT    (1u << 1)
#define USB_TOPIC_STORAGE (1u << 2)
#define USB_TOPIC_ALL     (USB_TOPIC_GADGET | USB_TOPIC_PORT | USB_TOPIC_STORAGE)

#define USB_MAX_CLIENTS   16
#define USB_MAX_VOLUMES   32
#define USB_MAX_EJECTED   32
#define USB_MAX_LINE      65536

#define DEFAULT_SOCK_PATH    "/run/robot-bridge/usb.sock"
#define DEFAULT_GADGET_DIR   "/sys/kernel/config/usb_gadget/blanc"
#define DEFAULT_FFS_DIR      "/dev/usb-ffs"
#define DEFAULT_STORAGE_DIR  "/run/robot-usb-storage"
#define DEFAULT_ALIAS_DIR    "/run/media/hcg"
#define TETHER_NET_DROPIN_DIR "/run/systemd/network/10-usb0.network.d"
#define TETHER_NET_DROPIN    "/run/systemd/network/10-usb0.network.d/20-robot-tether.conf"

typedef struct usb_port_state {
    bool connected;
    char port_name[32];
    char data_role[16];     /* "device" | "host" | "none" */
    char power_role[16];    /* "sink" | "source" | "none" */
    char mode[16];          /* "ufp" | "dfp" | "none" */
    bool can_change_mode;
    bool can_change_data_role;
    bool can_change_power_role;
    char udc_name[64];
    char udc_state[32];     /* "configured" | "not attached" | ... */
    char speed[32];         /* "high-speed" | "super-speed" | "UNKNOWN" */
} usb_port_state_t;

typedef struct usb_volume {
    bool active;
    char dev_name[64];      /* e.g. "sda1" */
    char dev_path[96];      /* e.g. "/dev/sda1" */
    char fs_uuid[64];       /* vold-safe uppercase hex+hyphen */
    char fs_type[32];       /* "vfat" | "exfat" | "ntfs" | "ext4" | ... */
    char label[128];
    char mount_path[512];   /* "/run/robot-usb-storage/<fs_uuid>" */
    char alias_path[512];   /* "/run/media/hcg/<safe_label>" */
    char orig_mount[512];   /* non-empty if bind-mounted from an existing host mount */
    bool is_bind_mount;
    bool read_only;
    uint64_t size_bytes;
} usb_volume_t;

typedef struct usb_client usb_client_t;
typedef struct usb_mgr usb_mgr_t;

struct usb_client {
    usb_mgr_t *mgr;
    int fd;
    uint64_t client_id;
    uid_t peer_uid;
    pid_t peer_pid;
    uint32_t topics;
    pthread_mutex_t write_lock;
    volatile bool closed;
    bool active;
    pthread_t thread;
};

struct usb_mgr {
    char sock_path[256];
    char gadget_dir[256];
    char ffs_dir[256];
    char storage_dir[256];
    char alias_dir[256];
    bool enable_gadget;
    bool enable_storage;
    volatile bool stop_requested;

    int listen_fd;
    ino_t sock_ino;
    dev_t sock_dev;
    bool has_sock_stat;

    pthread_mutex_t clients_lock;
    usb_client_t *clients[USB_MAX_CLIENTS];
    uint64_t next_client_id;

    pthread_mutex_t gadget_lock;
    char udc_name[64];
    uint64_t android_functions;
    uint64_t desired_android_functions;
    bool functions_applied;
    bool tethering_enabled;
    bool link_rndis;
    bool link_acm;
    bool link_adb;
    bool link_mtp;
    bool link_ptp;

    pthread_mutex_t port_lock;
    usb_port_state_t port;

    pthread_mutex_t vol_lock;
    usb_volume_t volumes[USB_MAX_VOLUMES];
    char ejected_devs[USB_MAX_EJECTED][64];
    int ejected_count;

    pthread_t mon_thread;
    bool mon_running;
};

static volatile sig_atomic_t g_stop_sig = 0;

static void on_signal(int sig) {
    (void)sig;
    g_stop_sig = 1;
}

/* =========================================================================
 * Low-level File, Process & Mount Helpers
 * ========================================================================= */
static bool read_file_trim(const char *path, char *out, size_t out_sz) {
    if (!path || !out || out_sz == 0) return false;
    out[0] = '\0';
    FILE *f = fopen(path, "r");
    if (!f) return false;
    size_t n = fread(out, 1, out_sz - 1, f);
    bool ok = !ferror(f);
    fclose(f);
    if (!ok) {
        out[0] = '\0';
        return false;
    }
    out[n] = '\0';
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' ||
                     out[n - 1] == ' '  || out[n - 1] == '\t')) {
        out[--n] = '\0';
    }
    return true;
}

static bool write_file_str(const char *path, const char *str) {
    if (!path || !str) return false;
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    size_t len = strlen(str);
    ssize_t w = write(fd, str, len);
    int saved = errno;
    close(fd);
    errno = saved;
    return (w == (ssize_t)len);
}

static bool write_file_create(const char *path, const char *str, mode_t mode) {
    if (!path || !str) return false;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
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
    close(fd);
    return ok;
}

static bool mkdir_p(const char *path, mode_t mode) {
    if (!path || !path[0]) return false;
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, mode) < 0 && errno != EEXIST) return false;
            *p = '/';
        }
    }
    if (mkdir(tmp, mode) < 0 && errno != EEXIST) return false;
    return true;
}

static bool exec_quiet(char *const argv[]) {
    if (!argv || !argv[0]) return false;
    pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) {
            dup2(dn, STDIN_FILENO);
            dup2(dn, STDOUT_FILENO);
            dup2(dn, STDERR_FILENO);
            close(dn);
        }
        execvp(argv[0], argv);
        _exit(127);
    }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

static bool exec_capture(char *const argv[], char *out, size_t out_sz) {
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
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) {
            dup2(dn, STDIN_FILENO);
            dup2(dn, STDERR_FILENO);
            close(dn);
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
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

static void unescape_mountinfo_path(const char *in, char *out, size_t out_sz) {
    size_t j = 0;
    for (size_t i = 0; in[i] && j + 1 < out_sz; i++) {
        if (in[i] == '\\' && in[i + 1] >= '0' && in[i + 1] <= '7' &&
            in[i + 2] >= '0' && in[i + 2] <= '7' &&
            in[i + 3] >= '0' && in[i + 3] <= '7') {
            int val = (in[i + 1] - '0') * 64 + (in[i + 2] - '0') * 8 + (in[i + 3] - '0');
            out[j++] = (char)val;
            i += 3;
        } else {
            out[j++] = in[i];
        }
    }
    out[j] = '\0';
}

static bool is_mountpoint_ex(const char *target, bool *is_shared_out) {
    if (is_shared_out) *is_shared_out = false;
    FILE *f = fopen("/proc/self/mountinfo", "r");
    if (!f) return false;
    char line[1024];
    bool found = false;
    while (fgets(line, sizeof(line), f)) {
        char mnt_raw[512] = {0};
        unsigned int id, parent, maj, min;
        char root[256] = {0};
        if (sscanf(line, "%u %u %u:%u %255s %511s", &id, &parent, &maj, &min, root, mnt_raw) == 6) {
            char mnt[512];
            unescape_mountinfo_path(mnt_raw, mnt, sizeof(mnt));
            if (strcmp(mnt, target) == 0) {
                found = true;
                if (is_shared_out) {
                    char *sep = strstr(line, " - ");
                    if (sep) {
                        *sep = '\0';
                        if (strstr(line, "shared:") != NULL) *is_shared_out = true;
                    }
                }
            }
        }
    }
    fclose(f);
    return found;
}

static bool find_existing_mount_for_dev(dev_t rdev, const char *exclude_prefix,
                                        char *out_path, size_t out_sz) {
    if (out_path && out_sz > 0) out_path[0] = '\0';
    FILE *f = fopen("/proc/self/mountinfo", "r");
    if (!f) return false;
    unsigned int want_maj = major(rdev);
    unsigned int want_min = minor(rdev);
    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        unsigned int id, parent, maj, min;
        char root[256] = {0}, mnt_raw[512] = {0};
        if (sscanf(line, "%u %u %u:%u %255s %511s", &id, &parent, &maj, &min, root, mnt_raw) == 6) {
            if (maj == want_maj && min == want_min && strcmp(root, "/") == 0) {
                char mnt[512];
                unescape_mountinfo_path(mnt_raw, mnt, sizeof(mnt));
                if (exclude_prefix && exclude_prefix[0] &&
                    strncmp(mnt, exclude_prefix, strlen(exclude_prefix)) == 0) {
                    continue;
                }
                if (out_path && out_sz > 0) snprintf(out_path, out_sz, "%.*s", (int)(out_sz - 1), mnt);
                fclose(f);
                return true;
            }
        }
    }
    fclose(f);
    return false;
}

static bool ensure_shared_mount_root(const char *dir) {
    if (!mkdir_p(dir, 0755)) return false;
    chmod(dir, 0755);
    bool is_shared = false;
    bool is_mp = is_mountpoint_ex(dir, &is_shared);
    if (!is_mp) {
        if (mount(dir, dir, NULL, MS_BIND, NULL) < 0) {
            fprintf(stderr, "[robot-usb-mgr] bind mount %s failed: %s\n", dir, strerror(errno));
            return false;
        }
    }
    if (!is_shared) {
        if (mount(NULL, dir, NULL, MS_REC | MS_SHARED, NULL) < 0) {
            fprintf(stderr, "[robot-usb-mgr] make-rshared %s failed: %s\n", dir, strerror(errno));
            return false;
        }
    }
    return true;
}

/* =========================================================================
 * Thread-safe NDJSON Messaging & Broadcast
 * ========================================================================= */
static bool send_line(usb_client_t *c, const char *json_line) {
    if (!c || c->closed || c->fd < 0 || !json_line) return false;
    size_t len = strlen(json_line);
    bool add_nl = (len == 0 || json_line[len - 1] != '\n');
    size_t total = len + (add_nl ? 1 : 0);
    char *buf = malloc(total);
    if (!buf) return false;
    memcpy(buf, json_line, len);
    if (add_nl) buf[len] = '\n';

    pthread_mutex_lock(&c->write_lock);
    bool ok = true;
    if (c->closed || c->fd < 0) {
        ok = false;
    } else {
        size_t off = 0;
        while (off < total) {
            ssize_t w = send(c->fd, buf + off, total - off, MSG_NOSIGNAL);
            if (w < 0) {
                if (errno == EINTR) continue;
                ok = false;
                break;
            }
            if (w == 0) { ok = false; break; }
            off += (size_t)w;
        }
    }
    pthread_mutex_unlock(&c->write_lock);
    free(buf);
    return ok;
}

static void send_ok(usb_client_t *c, int64_t id, const char *extra) {
    sbuf_t sb;
    sbuf_init(&sb, (extra ? strlen(extra) : 0) + 64);
    if (extra && extra[0]) {
        sbuf_printf(&sb, "{\"id\":%lld,\"ok\":true,%s}", (long long)id, extra);
    } else {
        sbuf_printf(&sb, "{\"id\":%lld,\"ok\":true}", (long long)id);
    }
    send_line(c, sb.data);
    sbuf_free(&sb);
}

static void send_err(usb_client_t *c, int64_t id, const char *msg) {
    sbuf_t sb;
    sbuf_init(&sb, 128);
    sbuf_printf(&sb, "{\"id\":%lld,\"ok\":false,\"error\":", (long long)id);
    sbuf_append_json_str(&sb, msg ? msg : "error");
    sbuf_append_char(&sb, '}');
    send_line(c, sb.data);
    sbuf_free(&sb);
}

static void broadcast_event(usb_mgr_t *mgr, uint32_t topic_bit, const char *json_line) {
    if (!mgr || !json_line) return;
    pthread_mutex_lock(&mgr->clients_lock);
    for (int i = 0; i < USB_MAX_CLIENTS; i++) {
        usb_client_t *cl = mgr->clients[i];
        if (cl && cl->active && !cl->closed && (cl->topics & topic_bit)) {
            send_line(cl, json_line);
        }
    }
    pthread_mutex_unlock(&mgr->clients_lock);
}

/* =========================================================================
 * Type-C Port & UDC State Discovery
 * ========================================================================= */
static bool discover_udc(char *out, size_t out_sz) {
    out[0] = '\0';
    DIR *d = opendir("/sys/class/udc");
    if (!d) return false;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        snprintf(out, out_sz, "%.*s", (int)(out_sz - 1), de->d_name);
        closedir(d);
        return true;
    }
    closedir(d);
    return false;
}

static void extract_bracketed_role(const char *raw, char *out, size_t out_sz) {
    out[0] = '\0';
    if (!raw || !raw[0]) return;
    const char *lb = strchr(raw, '[');
    const char *rb = lb ? strchr(lb + 1, ']') : NULL;
    if (lb && rb && rb > lb + 1) {
        size_t n = (size_t)(rb - lb - 1);
        if (n >= out_sz) n = out_sz - 1;
        memcpy(out, lb + 1, n);
        out[n] = '\0';
    } else {
        snprintf(out, out_sz, "%s", raw);
    }
}

static bool has_external_usb_host_device(void) {
    DIR *d = opendir("/sys/bus/usb/devices");
    if (!d) return false;
    struct dirent *de;
    bool found = false;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        /* Skip root hubs ("usb1", "usb2") and interfaces ("1-1:1.0") */
        if (strncmp(de->d_name, "usb", 3) == 0) continue;
        if (strchr(de->d_name, ':') != NULL) continue;
        found = true;
        break;
    }
    closedir(d);
    return found;
}

static void probe_port_state(usb_mgr_t *mgr, usb_port_state_t *st) {
    memset(st, 0, sizeof(*st));
    snprintf(st->port_name, sizeof(st->port_name), "port0");
    snprintf(st->data_role, sizeof(st->data_role), "none");
    snprintf(st->power_role, sizeof(st->power_role), "none");
    snprintf(st->mode, sizeof(st->mode), "none");
    snprintf(st->udc_state, sizeof(st->udc_state), "not attached");
    snprintf(st->speed, sizeof(st->speed), "UNKNOWN");

    pthread_mutex_lock(&mgr->gadget_lock);
    if (mgr->udc_name[0]) {
        snprintf(st->udc_name, sizeof(st->udc_name), "%s", mgr->udc_name);
    }
    pthread_mutex_unlock(&mgr->gadget_lock);

    if (!st->udc_name[0]) {
        discover_udc(st->udc_name, sizeof(st->udc_name));
    }

    if (st->udc_name[0]) {
        char p[256];
        snprintf(p, sizeof(p), "/sys/class/udc/%s/state", st->udc_name);
        read_file_trim(p, st->udc_state, sizeof(st->udc_state));
        snprintf(p, sizeof(p), "/sys/class/udc/%s/current_speed", st->udc_name);
        if (!read_file_trim(p, st->speed, sizeof(st->speed)) || !st->speed[0]) {
            snprintf(st->speed, sizeof(st->speed), "UNKNOWN");
        }
    }

    /* Inspect /sys/class/typec/port0 if present */
    char typec_dir[128] = "/sys/class/typec/port0";
    bool has_typec = (access(typec_dir, F_OK) == 0);
    if (!has_typec) {
        DIR *td = opendir("/sys/class/typec");
        if (td) {
            struct dirent *de;
            while ((de = readdir(td)) != NULL) {
                if (strncmp(de->d_name, "port", 4) == 0 && strchr(de->d_name, '-') == NULL) {
                    snprintf(st->port_name, sizeof(st->port_name), "%.31s", de->d_name);
                    snprintf(typec_dir, sizeof(typec_dir), "/sys/class/typec/%.31s", de->d_name);
                    has_typec = true;
                    break;
                }
            }
            closedir(td);
        }
    }

    bool partner_present = false;
    if (has_typec) {
        char p[256], raw[128];
        snprintf(p, sizeof(p), "/sys/class/typec/%s-partner", st->port_name);
        partner_present = (access(p, F_OK) == 0);

        snprintf(p, sizeof(p), "%s/port_type", typec_dir);
        if (read_file_trim(p, raw, sizeof(raw))) {
            st->can_change_mode = (strstr(raw, "dual") != NULL);
        }

        snprintf(p, sizeof(p), "%s/data_role", typec_dir);
        if (read_file_trim(p, raw, sizeof(raw))) {
            char cur[32];
            extract_bracketed_role(raw, cur, sizeof(cur));
            if (strcmp(cur, "host") == 0 || strcmp(cur, "device") == 0) {
                snprintf(st->data_role, sizeof(st->data_role), "%.15s", cur);
            }
            st->can_change_data_role = (strstr(raw, "host") != NULL && strstr(raw, "device") != NULL);
        }

        snprintf(p, sizeof(p), "%s/power_role", typec_dir);
        if (read_file_trim(p, raw, sizeof(raw))) {
            char cur[32];
            extract_bracketed_role(raw, cur, sizeof(cur));
            if (strcmp(cur, "source") == 0 || strcmp(cur, "sink") == 0) {
                snprintf(st->power_role, sizeof(st->power_role), "%.15s", cur);
            }
            st->can_change_power_role = (strstr(raw, "source") != NULL && strstr(raw, "sink") != NULL);
        }
    }

    /* Check /sys/class/usb_role for current DRD role fallback */
    char usb_role[32] = {0};
    DIR *rd = opendir("/sys/class/usb_role");
    if (rd) {
        struct dirent *de;
        while ((de = readdir(rd)) != NULL) {
            if (de->d_name[0] == '.') continue;
            char rp[256];
            snprintf(rp, sizeof(rp), "/sys/class/usb_role/%.128s/role", de->d_name);
            if (read_file_trim(rp, usb_role, sizeof(usb_role)) && usb_role[0] &&
                strcmp(usb_role, "none") != 0) {
                break;
            }
        }
        closedir(rd);
    }

    bool udc_attached = (st->udc_state[0] && strcmp(st->udc_state, "not attached") != 0);
    bool host_devs = has_external_usb_host_device();

    if (udc_attached) {
        st->connected = true;
        snprintf(st->data_role, sizeof(st->data_role), "device");
        if (strcmp(st->power_role, "source") != 0) {
            snprintf(st->power_role, sizeof(st->power_role), "sink");
        }
        snprintf(st->mode, sizeof(st->mode), "ufp");
    } else if (strcmp(usb_role, "host") == 0 ||
               (partner_present && strcmp(st->data_role, "host") == 0) ||
               host_devs) {
        st->connected = true;
        snprintf(st->data_role, sizeof(st->data_role), "host");
        if (strcmp(st->power_role, "sink") != 0) {
            snprintf(st->power_role, sizeof(st->power_role), "source");
        }
        snprintf(st->mode, sizeof(st->mode), "dfp");
    } else if (partner_present) {
        st->connected = true;
        if (strcmp(st->data_role, "host") == 0) {
            snprintf(st->mode, sizeof(st->mode), "dfp");
        } else if (strcmp(st->data_role, "device") == 0) {
            snprintf(st->mode, sizeof(st->mode), "ufp");
        } else {
            snprintf(st->data_role, sizeof(st->data_role), "device");
            snprintf(st->mode, sizeof(st->mode), "ufp");
        }
        if (strcmp(st->power_role, "none") == 0) {
            snprintf(st->power_role, sizeof(st->power_role),
                     strcmp(st->mode, "dfp") == 0 ? "source" : "sink");
        }
    } else {
        st->connected = false;
        snprintf(st->data_role, sizeof(st->data_role), "none");
        snprintf(st->power_role, sizeof(st->power_role), "none");
        snprintf(st->mode, sizeof(st->mode), "none");
    }
}

static char *format_port_fields(const usb_port_state_t *st) {
    sbuf_t sb;
    sbuf_init(&sb, 384);
    sbuf_append(&sb, "\"portName\":");
    sbuf_append_json_str(&sb, st->port_name);
    sbuf_printf(&sb, ",\"connected\":%s,\"dataRole\":", st->connected ? "true" : "false");
    sbuf_append_json_str(&sb, st->data_role);
    sbuf_append(&sb, ",\"powerRole\":");
    sbuf_append_json_str(&sb, st->power_role);
    sbuf_append(&sb, ",\"mode\":");
    sbuf_append_json_str(&sb, st->mode);
    sbuf_printf(&sb, ",\"canChangeMode\":%s,\"canChangeDataRole\":%s,\"canChangePowerRole\":%s,\"udc\":",
                st->can_change_mode ? "true" : "false",
                st->can_change_data_role ? "true" : "false",
                st->can_change_power_role ? "true" : "false");
    sbuf_append_json_str(&sb, st->udc_name);
    sbuf_append(&sb, ",\"udcState\":");
    sbuf_append_json_str(&sb, st->udc_state);
    sbuf_append(&sb, ",\"speed\":");
    sbuf_append_json_str(&sb, st->speed);
    return sbuf_detach(&sb);
}

static char *format_port_event(const usb_port_state_t *st) {
    char *fields = format_port_fields(st);
    sbuf_t sb;
    sbuf_init(&sb, strlen(fields) + 64);
    sbuf_printf(&sb, "{\"event\":\"usb_port_changed\",%s}", fields);
    free(fields);
    return sbuf_detach(&sb);
}

/* =========================================================================
 * Shared USB Composite Gadget (ConfigFS + FunctionFS + Host NAT Tethering)
 * ========================================================================= */
static bool ffs_is_ready(const usb_mgr_t *mgr, const char *name) {
    char p[320];
    snprintf(p, sizeof(p), "%s/%s/ep1", mgr->ffs_dir, name);
    return access(p, F_OK) == 0;
}

/* An empty ConfigFS UDC means unbound. A bound UDC with no cable is healthy. */
static bool read_gadget_udc(const usb_mgr_t *mgr, char *name, size_t size) {
    char path[320];
    snprintf(path, sizeof(path), "%s/UDC", mgr->gadget_dir);
    return read_file_trim(path, name, size);
}

static bool mount_ffs_instance(const usb_mgr_t *mgr, const char *name,
                               unsigned int uid, unsigned int gid) {
    char dir[320];
    snprintf(dir, sizeof(dir), "%s/%s", mgr->ffs_dir, name);
    if (!mkdir_p(dir, 0755)) return false;
    chmod(dir, 0755);

    if (is_mountpoint_ex(dir, NULL)) return true;

    char opts[128];
    snprintf(opts, sizeof(opts), "rmode=0555,fmode=0666,uid=%u,gid=%u", uid, gid);
    if (mount(name, dir, "functionfs", 0, opts) < 0) {
        fprintf(stderr, "[robot-usb-mgr] mount functionfs(%s) at %s failed: %s\n",
                name, dir, strerror(errno));
        return false;
    }
    fprintf(stderr, "[robot-usb-mgr] mounted functionfs '%s' at %s\n", name, dir);
    return true;
}

static void set_usb_tethering_nat(usb_mgr_t *mgr, bool enable) {
    if (mgr->tethering_enabled == enable) return;

    if (enable) {
        (void)write_file_str("/proc/sys/net/ipv4/ip_forward", "1");

        /* Configure isolated nftables table for usb0 -> upstream NAT without touching Waydroid rules */
        char *nft_del[] = { "nft", "delete", "table", "inet", "robot_usb_tether", NULL };
        (void)exec_quiet(nft_del);

        char *nft_add[] = {
            "nft", "-f", "-", NULL
        };
        int pfd[2];
        bool nft_ok = false;
        if (pipe2(pfd, O_CLOEXEC) == 0) {
            pid_t pid = fork();
            if (pid == 0) {
                dup2(pfd[0], STDIN_FILENO);
                int dn = open("/dev/null", O_RDWR);
                if (dn >= 0) {
                    dup2(dn, STDOUT_FILENO);
                    dup2(dn, STDERR_FILENO);
                    close(dn);
                }
                close(pfd[0]);
                close(pfd[1]);
                execvp(nft_add[0], nft_add);
                _exit(127);
            }
            close(pfd[0]);
            if (pid > 0) {
                const char *rules =
                    "table inet robot_usb_tether {\n"
                    "  chain forward {\n"
                    "    type filter hook forward priority -5; policy accept;\n"
                    "    iifname \"usb0\" accept\n"
                    "    oifname \"usb0\" ct state established,related accept\n"
                    "  }\n"
                    "  chain postrouting {\n"
                    "    type nat hook postrouting priority srcnat; policy accept;\n"
                    "    ip saddr 172.16.42.0/24 oifname != \"usb0\" masquerade\n"
                    "  }\n"
                    "}\n";
                ssize_t wr = write(pfd[1], rules, strlen(rules));
                (void)wr;
                close(pfd[1]);
                int st = 0;
                while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
                nft_ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
            } else {
                close(pfd[1]);
            }
        }
        if (!nft_ok) {
            char *ipt1[] = { "iptables", "-t", "nat", "-C", "POSTROUTING",
                             "-s", "172.16.42.0/24", "!", "-o", "usb0", "-j", "MASQUERADE", NULL };
            if (!exec_quiet(ipt1)) {
                char *ipt2[] = { "iptables", "-t", "nat", "-A", "POSTROUTING",
                                 "-s", "172.16.42.0/24", "!", "-o", "usb0", "-j", "MASQUERADE", NULL };
                (void)exec_quiet(ipt2);
            }
            char *ipt3[] = { "iptables", "-C", "FORWARD", "-i", "usb0", "-j", "ACCEPT", NULL };
            if (!exec_quiet(ipt3)) {
                char *ipt4[] = { "iptables", "-A", "FORWARD", "-i", "usb0", "-j", "ACCEPT", NULL };
                (void)exec_quiet(ipt4);
            }
        }

        mkdir_p(TETHER_NET_DROPIN_DIR, 0755);
        write_file_create(TETHER_NET_DROPIN,
                          "[DHCPServer]\nEmitDNS=yes\nEmitRouter=yes\n", 0644);
        char *net_reload[] = { "networkctl", "reload", NULL };
        (void)exec_quiet(net_reload);
        mgr->tethering_enabled = true;
        fprintf(stderr, "[robot-usb-mgr] enabled host usb0 NAT tethering\n");
    } else {
        char *nft_del[] = { "nft", "delete", "table", "inet", "robot_usb_tether", NULL };
        if (!exec_quiet(nft_del)) {
            char *ipt1[] = { "iptables", "-t", "nat", "-D", "POSTROUTING",
                             "-s", "172.16.42.0/24", "!", "-o", "usb0", "-j", "MASQUERADE", NULL };
            (void)exec_quiet(ipt1);
            char *ipt2[] = { "iptables", "-D", "FORWARD", "-i", "usb0", "-j", "ACCEPT", NULL };
            (void)exec_quiet(ipt2);
        }
        unlink(TETHER_NET_DROPIN);
        char *net_reload[] = { "networkctl", "reload", NULL };
        (void)exec_quiet(net_reload);
        mgr->tethering_enabled = false;
        fprintf(stderr, "[robot-usb-mgr] disabled host usb0 NAT tethering (SSH preserved)\n");
    }
}

static void sync_linked_flags_from_sysfs(usb_mgr_t *mgr) {
    char p[320];
    snprintf(p, sizeof(p), "%s/configs/c.1/rndis.usb0", mgr->gadget_dir);
    mgr->link_rndis = (access(p, F_OK) == 0);
    snprintf(p, sizeof(p), "%s/configs/c.1/acm.usb0", mgr->gadget_dir);
    mgr->link_acm = (access(p, F_OK) == 0);
    snprintf(p, sizeof(p), "%s/configs/c.1/ffs.adb", mgr->gadget_dir);
    mgr->link_adb = (access(p, F_OK) == 0);
    snprintf(p, sizeof(p), "%s/configs/c.1/ffs.mtp", mgr->gadget_dir);
    mgr->link_mtp = (access(p, F_OK) == 0);
    snprintf(p, sizeof(p), "%s/configs/c.1/ffs.ptp", mgr->gadget_dir);
    mgr->link_ptp = (access(p, F_OK) == 0);
}

static void clear_config_symlinks(const usb_mgr_t *mgr) {
    static const char *const kNames[] = {
        "rndis.usb0", "acm.usb0", "ffs.adb", "ffs.mtp", "ffs.ptp"
    };
    char p[320];
    snprintf(p, sizeof(p), "%s/os_desc/c.1", mgr->gadget_dir);
    unlink(p);
    for (size_t i = 0; i < sizeof(kNames) / sizeof(kNames[0]); i++) {
        snprintf(p, sizeof(p), "%s/configs/c.1/%s", mgr->gadget_dir, kNames[i]);
        unlink(p);
    }
}

static bool link_gadget_function(const usb_mgr_t *mgr, const char *fn_name) {
    char src[320], dst[320];
    snprintf(src, sizeof(src), "%s/functions/%s", mgr->gadget_dir, fn_name);
    snprintf(dst, sizeof(dst), "%s/configs/c.1/%s", mgr->gadget_dir, fn_name);
    unlink(dst);
    if (symlink(src, dst) < 0) {
        fprintf(stderr, "[robot-usb-mgr] symlink %s -> %s failed: %s\n",
                src, dst, strerror(errno));
        return false;
    }
    return true;
}

static bool setup_gadget_infrastructure(usb_mgr_t *mgr) {
    if (!mgr->enable_gadget) return true;

    /* Ensure configfs is mounted when using the real default gadget path */
    if (strncmp(mgr->gadget_dir, "/sys/kernel/config/", 19) == 0) {
        if (access("/sys/kernel/config/usb_gadget", F_OK) != 0) {
            mkdir_p("/sys/kernel/config", 0755);
            (void)mount("none", "/sys/kernel/config", "configfs", 0, NULL);
        }
        if (access("/sys/kernel/config/usb_gadget", F_OK) != 0) {
            fprintf(stderr, "[robot-usb-mgr] WARNING: configfs usb_gadget unavailable\n");
            return false;
        }
    }

    if (!discover_udc(mgr->udc_name, sizeof(mgr->udc_name))) {
        fprintf(stderr, "[robot-usb-mgr] WARNING: no UDC found in /sys/class/udc\n");
    }

    char p[384];
    mkdir_p(mgr->gadget_dir, 0755);

    snprintf(p, sizeof(p), "%s/idVendor", mgr->gadget_dir);
    (void)write_file_str(p, "0x22b8");
    snprintf(p, sizeof(p), "%s/idProduct", mgr->gadget_dir);
    (void)write_file_str(p, "0x7400");
    snprintf(p, sizeof(p), "%s/bcdDevice", mgr->gadget_dir);
    (void)write_file_str(p, "0x0100");
    snprintf(p, sizeof(p), "%s/bcdUSB", mgr->gadget_dir);
    (void)write_file_str(p, "0x0200");
    snprintf(p, sizeof(p), "%s/bDeviceClass", mgr->gadget_dir);
    (void)write_file_str(p, "0xef");
    snprintf(p, sizeof(p), "%s/bDeviceSubClass", mgr->gadget_dir);
    (void)write_file_str(p, "0x02");
    snprintf(p, sizeof(p), "%s/bDeviceProtocol", mgr->gadget_dir);
    (void)write_file_str(p, "0x01");

    snprintf(p, sizeof(p), "%s/strings/0x409", mgr->gadget_dir);
    mkdir_p(p, 0755);
    snprintf(p, sizeof(p), "%s/strings/0x409/serialnumber", mgr->gadget_dir);
    (void)write_file_str(p, "blanc-arch");
    snprintf(p, sizeof(p), "%s/strings/0x409/manufacturer", mgr->gadget_dir);
    (void)write_file_str(p, "Motorola");
    snprintf(p, sizeof(p), "%s/strings/0x409/product", mgr->gadget_dir);
    (void)write_file_str(p, "Razr Fold");

    snprintf(p, sizeof(p), "%s/os_desc/use", mgr->gadget_dir);
    (void)write_file_str(p, "1");
    snprintf(p, sizeof(p), "%s/os_desc/b_vendor_code", mgr->gadget_dir);
    (void)write_file_str(p, "0x1");
    snprintf(p, sizeof(p), "%s/os_desc/qw_sign", mgr->gadget_dir);
    (void)write_file_str(p, "MSFT100");

    snprintf(p, sizeof(p), "%s/configs/c.1/strings/0x409", mgr->gadget_dir);
    mkdir_p(p, 0755);
    snprintf(p, sizeof(p), "%s/configs/c.1/MaxPower", mgr->gadget_dir);
    (void)write_file_str(p, "500");

    /* Create function instances (creating functions/ffs.* does NOT disturb a bound UDC) */
    snprintf(p, sizeof(p), "%s/functions/rndis.usb0", mgr->gadget_dir);
    if (mkdir(p, 0755) == 0 || errno == EEXIST) {
        char cur_udc[64] = {0};
        char udc_p[320];
        snprintf(udc_p, sizeof(udc_p), "%s/UDC", mgr->gadget_dir);
        read_file_trim(udc_p, cur_udc, sizeof(cur_udc));
        if (!cur_udc[0]) {
            snprintf(p, sizeof(p), "%s/functions/rndis.usb0/dev_addr", mgr->gadget_dir);
            (void)write_file_str(p, "02:88:45:00:00:01");
            snprintf(p, sizeof(p), "%s/functions/rndis.usb0/host_addr", mgr->gadget_dir);
            (void)write_file_str(p, "02:88:45:00:00:02");
        }
        snprintf(p, sizeof(p), "%s/functions/rndis.usb0/os_desc/interface.rndis/compatible_id",
                 mgr->gadget_dir);
        (void)write_file_str(p, "RNDIS");
        snprintf(p, sizeof(p), "%s/functions/rndis.usb0/os_desc/interface.rndis/sub_compatible_id",
                 mgr->gadget_dir);
        (void)write_file_str(p, "5162001");
    }

    snprintf(p, sizeof(p), "%s/functions/acm.usb0", mgr->gadget_dir);
    (void)mkdir(p, 0755);
    snprintf(p, sizeof(p), "%s/functions/ffs.adb", mgr->gadget_dir);
    (void)mkdir(p, 0755);
    snprintf(p, sizeof(p), "%s/functions/ffs.mtp", mgr->gadget_dir);
    (void)mkdir(p, 0755);
    snprintf(p, sizeof(p), "%s/functions/ffs.ptp", mgr->gadget_dir);
    (void)mkdir(p, 0755);

    /* Mount FunctionFS under shared /dev/usb-ffs so Waydroid LXC (rslave) sees ep0..ep3 */
    ensure_shared_mount_root(mgr->ffs_dir);
    mount_ffs_instance(mgr, "adb", 1000, 2000);
    mount_ffs_instance(mgr, "mtp", 1000, 1024);
    mount_ffs_instance(mgr, "ptp", 1000, 1024);

    /* A manager restart can inherit a live composite, or its links after FFS closed. */
    sync_linked_flags_from_sysfs(mgr);
    mgr->desired_android_functions = (mgr->link_adb ? USB_FUNC_ADB : 0) |
                                     (mgr->link_mtp ? USB_FUNC_MTP : 0) |
                                     (mgr->link_ptp ? USB_FUNC_PTP : 0);

    /* Ensure baseline RNDIS+ACM is bound if UDC is not already bound */
    char cur_udc[64] = {0};
    if (!read_gadget_udc(mgr, cur_udc, sizeof(cur_udc))) return false;
    if (!cur_udc[0] && mgr->udc_name[0]) {
        clear_config_symlinks(mgr);
        link_gadget_function(mgr, "rndis.usb0");
        link_gadget_function(mgr, "acm.usb0");
        snprintf(p, sizeof(p), "%s/configs/c.1/strings/0x409/configuration", mgr->gadget_dir);
        (void)write_file_str(p, "RNDIS+ACM");
        snprintf(p, sizeof(p), "%s/UDC", mgr->gadget_dir);
        if (write_file_str(p, mgr->udc_name)) {
            fprintf(stderr, "[robot-usb-mgr] bound baseline RNDIS+ACM gadget to %s\n",
                    mgr->udc_name);
        }
    } else if (cur_udc[0]) {
        snprintf(mgr->udc_name, sizeof(mgr->udc_name), "%s", cur_udc);
        mgr->android_functions = mgr->desired_android_functions;
    }

    sync_linked_flags_from_sysfs(mgr);
    mgr->functions_applied = true;
    return true;
}

static bool wait_for_ffs_ready(const usb_mgr_t *mgr, const char *name, int timeout_ms) {
    if (ffs_is_ready(mgr, name)) return true;
    int waited = 0;
    while (waited < timeout_ms && !mgr->stop_requested) {
        usleep(25000);
        waited += 25;
        if (ffs_is_ready(mgr, name)) return true;
    }
    return ffs_is_ready(mgr, name);
}

static char *format_gadget_fields(usb_mgr_t *mgr) {
    usb_port_state_t pst;
    pthread_mutex_lock(&mgr->port_lock);
    pst = mgr->port;
    pthread_mutex_unlock(&mgr->port_lock);

    char bound_udc[64] = {0};
    bool bound = !mgr->enable_gadget ||
                 (read_gadget_udc(mgr, bound_udc, sizeof(bound_udc)) && bound_udc[0]);
    sbuf_t sb;
    sbuf_init(&sb, 384);
    sbuf_printf(&sb, "\"functions\":%llu,\"applied\":%s,\"tetheringEnabled\":%s,\"udc\":",
                (unsigned long long)mgr->android_functions,
                (bound && mgr->functions_applied) ? "true" : "false",
                mgr->tethering_enabled ? "true" : "false");
    sbuf_append_json_str(&sb, mgr->enable_gadget ? bound_udc : mgr->udc_name);
    sbuf_append(&sb, ",\"udcState\":");
    sbuf_append_json_str(&sb, pst.udc_state);
    sbuf_append(&sb, ",\"speed\":");
    sbuf_append_json_str(&sb, pst.speed);
    sbuf_append(&sb, ",\"activeFunctions\":[");
    bool first = true;
    if (mgr->link_rndis) { sbuf_append(&sb, "\"rndis\""); first = false; }
    if (mgr->link_acm)   { sbuf_printf(&sb, "%s\"acm\"", first ? "" : ","); first = false; }
    if (mgr->link_mtp)   { sbuf_printf(&sb, "%s\"mtp\"", first ? "" : ","); first = false; }
    if (mgr->link_ptp)   { sbuf_printf(&sb, "%s\"ptp\"", first ? "" : ","); first = false; }
    if (mgr->link_adb)   { sbuf_printf(&sb, "%s\"adb\"", first ? "" : ","); first = false; }
    sbuf_append(&sb, "],\"ffsReady\":{");
    sbuf_printf(&sb, "\"adb\":%s,\"mtp\":%s,\"ptp\":%s}",
                ffs_is_ready(mgr, "adb") ? "true" : "false",
                ffs_is_ready(mgr, "mtp") ? "true" : "false",
                ffs_is_ready(mgr, "ptp") ? "true" : "false");
    return sbuf_detach(&sb);
}

enum gadget_request { GADGET_SET, GADGET_RESET, GADGET_RECONCILE };

static bool apply_gadget_functions(usb_mgr_t *mgr, uint64_t funcs, int timeout_ms,
                                   enum gadget_request request, char *err_out, size_t err_sz) {
    bool force_rebind = request == GADGET_RESET;
    if (err_out && err_sz > 0) err_out[0] = '\0';
    if (timeout_ms < 200) timeout_ms = 200;
    if (timeout_ms > 4000) timeout_ms = 4000;

    bool want_adb = (funcs & USB_FUNC_ADB) != 0;
    bool want_mtp = (funcs & USB_FUNC_MTP) != 0;
    bool want_ptp = (!want_mtp) && ((funcs & USB_FUNC_PTP) != 0);
    bool want_tether = ((funcs & (USB_FUNC_RNDIS | USB_FUNC_NCM)) != 0);

    if (!mgr->enable_gadget) {
        pthread_mutex_lock(&mgr->gadget_lock);
        mgr->android_functions = funcs;
        mgr->functions_applied = true;
        mgr->tethering_enabled = want_tether;
        pthread_mutex_unlock(&mgr->gadget_lock);
        return true;
    }

    /* Wait outside gadget_lock for requested FunctionFS endpoints to write descriptors */
    bool adb_ready = false;
    bool mtp_ready = false;
    bool ptp_ready = false;

    if (want_adb) {
        adb_ready = wait_for_ffs_ready(mgr, "adb", timeout_ms);
        if (!adb_ready) {
            fprintf(stderr, "[robot-usb-mgr] WARNING: ffs.adb ep1 not ready within %dms\n",
                    timeout_ms);
        }
    }
    if (want_mtp) {
        mtp_ready = wait_for_ffs_ready(mgr, "mtp", timeout_ms);
        if (!mtp_ready) {
            fprintf(stderr, "[robot-usb-mgr] WARNING: ffs.mtp ep1 not ready within %dms\n",
                    timeout_ms);
        }
    }
    if (want_ptp) {
        ptp_ready = wait_for_ffs_ready(mgr, "ptp", timeout_ms);
        if (!ptp_ready) {
            fprintf(stderr, "[robot-usb-mgr] WARNING: ffs.ptp ep1 not ready within %dms\n",
                    timeout_ms);
        }
    }

    /* Always keep Linux rndis.usb0 alive; drop acm.usb0 during MTP/PTP to stay lean on EPs */
    bool new_rndis = true;
    bool new_mtp   = want_mtp && mtp_ready;
    bool new_ptp   = want_ptp && ptp_ready;
    bool new_adb   = want_adb && adb_ready;
    bool new_acm   = (!new_mtp && !new_ptp);

    pthread_mutex_lock(&mgr->gadget_lock);
    /* A newer HAL request may have won while the monitor waited for ep1. */
    if (request == GADGET_RECONCILE && funcs != mgr->desired_android_functions) {
        pthread_mutex_unlock(&mgr->gadget_lock);
        return false;
    }
    if (!mgr->udc_name[0]) discover_udc(mgr->udc_name, sizeof(mgr->udc_name));
    if (!mgr->udc_name[0]) {
        pthread_mutex_unlock(&mgr->gadget_lock);
        if (err_out) snprintf(err_out, err_sz, "no UDC available");
        return false;
    }

    char udc_p[320], cur_udc[64] = {0};
    snprintf(udc_p, sizeof(udc_p), "%s/UDC", mgr->gadget_dir);
    if (!read_file_trim(udc_p, cur_udc, sizeof(cur_udc))) {
        pthread_mutex_unlock(&mgr->gadget_lock);
        if (err_out) snprintf(err_out, err_sz, "cannot read gadget UDC");
        return false;
    }

    if (!cur_udc[0]) sync_linked_flags_from_sysfs(mgr);
    bool same_links = (mgr->link_rndis == new_rndis) &&
                      (mgr->link_acm   == new_acm)   &&
                      (mgr->link_adb   == new_adb)   &&
                      (mgr->link_mtp   == new_mtp)   &&
                      (mgr->link_ptp   == new_ptp);

    /* FFS teardown leaves the links intact. Reuse them when still suitable. */
    bool ok = true;
    if (same_links && !cur_udc[0] && write_file_str(udc_p, mgr->udc_name)) {
        fprintf(stderr, "[robot-usb-mgr] restored UDC binding on %s\n", mgr->udc_name);
    } else if (!cur_udc[0] || !same_links || force_rebind) {
        if (cur_udc[0]) {
            (void)write_file_str(udc_p, "\n");
            usleep(force_rebind ? 200000 : 80000);
        }

        clear_config_symlinks(mgr);

        sbuf_t cfg_label;
        sbuf_init(&cfg_label, 64);
        if (new_rndis) {
            ok = ok && link_gadget_function(mgr, "rndis.usb0");
            sbuf_append(&cfg_label, "RNDIS");
        }
        if (new_mtp) {
            ok = ok && link_gadget_function(mgr, "ffs.mtp");
            sbuf_append(&cfg_label, "+MTP");
        }
        if (new_ptp) {
            ok = ok && link_gadget_function(mgr, "ffs.ptp");
            sbuf_append(&cfg_label, "+PTP");
        }
        if (new_adb) {
            ok = ok && link_gadget_function(mgr, "ffs.adb");
            sbuf_append(&cfg_label, "+ADB");
        }
        if (new_acm) {
            ok = ok && link_gadget_function(mgr, "acm.usb0");
            sbuf_append(&cfg_label, "+ACM");
        }

        char cfg_str_p[320];
        snprintf(cfg_str_p, sizeof(cfg_str_p), "%s/configs/c.1/strings/0x409/configuration",
                 mgr->gadget_dir);
        (void)write_file_str(cfg_str_p, cfg_label.data);

        /* Link os_desc/c.1 -> configs/c.1 so Windows/Linux pick up MSFT100 RNDIS/MTP OS descriptors */
        {
            char os_src[320], os_dst[320];
            snprintf(os_src, sizeof(os_src), "%s/configs/c.1", mgr->gadget_dir);
            snprintf(os_dst, sizeof(os_dst), "%s/os_desc/c.1", mgr->gadget_dir);
            unlink(os_dst);
            (void)symlink(os_src, os_dst);
        }

        /* Bind UDC; rollback immediately to baseline RNDIS+ACM if kernel rejects composite */
        if (!ok || !write_file_str(udc_p, mgr->udc_name)) {
            int saved = errno;
            fprintf(stderr,
                    "[robot-usb-mgr] UDC bind failed for %s (%s); rolling back to RNDIS+ACM\n",
                    cfg_label.data, strerror(saved));
            (void)write_file_str(udc_p, "\n");
            usleep(50000);
            clear_config_symlinks(mgr);
            link_gadget_function(mgr, "rndis.usb0");
            link_gadget_function(mgr, "acm.usb0");
            (void)write_file_str(cfg_str_p, "RNDIS+ACM");
            (void)write_file_str(udc_p, mgr->udc_name);
            sync_linked_flags_from_sysfs(mgr);
            /* Baseline has no FFS links. Keep the request pending for the next poll. */
            mgr->desired_android_functions = funcs;
            mgr->android_functions &= ~(USB_FUNC_ADB | USB_FUNC_MTP | USB_FUNC_PTP);
            mgr->functions_applied = false;
            sbuf_free(&cfg_label);
            pthread_mutex_unlock(&mgr->gadget_lock);
            if (err_out) snprintf(err_out, err_sz, "UDC bind failed: %s", strerror(saved));
            return false;
        }
        fprintf(stderr, "[robot-usb-mgr] rebound composite gadget [%s] on %s\n",
                cfg_label.data, mgr->udc_name);
        sbuf_free(&cfg_label);
        sync_linked_flags_from_sysfs(mgr);
    }

    set_usb_tethering_nat(mgr, want_tether);

    /* Update recorded Android bitmask; report failure if requested MTP/PTP couldn't bind */
    uint64_t effective = 0;
    if (new_adb) effective |= USB_FUNC_ADB;
    if (new_mtp) effective |= USB_FUNC_MTP;
    if (new_ptp) effective |= USB_FUNC_PTP;
    if (want_tether) effective |= (funcs & USB_FUNC_NCM) ? USB_FUNC_NCM : USB_FUNC_RNDIS;
    mgr->desired_android_functions = funcs;
    mgr->android_functions = effective;
    mgr->functions_applied = (!want_adb || new_adb) && (!want_mtp || new_mtp) &&
                             (!want_ptp || new_ptp);

    bool missing_required_ffs = (want_mtp && !new_mtp) || (want_ptp && !new_ptp);
    if (missing_required_ffs) {
        if (err_out) snprintf(err_out, err_sz, "requested MTP/PTP FunctionFS ep0 not initialized");
    }

    char *fields = format_gadget_fields(mgr);
    pthread_mutex_unlock(&mgr->gadget_lock);

    sbuf_t ev;
    sbuf_init(&ev, strlen(fields) + 64);
    sbuf_printf(&ev, "{\"event\":\"usb_gadget_changed\",%s}", fields);
    broadcast_event(mgr, USB_TOPIC_GADGET, ev.data);
    sbuf_free(&ev);
    free(fields);

    return !missing_required_ffs;
}

/* =========================================================================
 * Shared USB OTG Storage Automounter (MS_SHARED -> Waydroid LXC rslave)
 * ========================================================================= */
static bool is_usb_block_device(const char *dev_name) {
    if (!dev_name || !dev_name[0]) return false;
    if (strncmp(dev_name, "loop", 4) == 0 || strncmp(dev_name, "zram", 4) == 0 ||
        strncmp(dev_name, "ram", 3) == 0  || strncmp(dev_name, "dm-", 3) == 0 ||
        strncmp(dev_name, "mmcblk", 6) == 0 || strncmp(dev_name, "nvme", 4) == 0) {
        return false;
    }
    /* Reject internal UFS / SCSI host devices that are not attached under a USB controller */
    char sys_p[256], real_p[PATH_MAX];
    snprintf(sys_p, sizeof(sys_p), "/sys/class/block/%s", dev_name);
    if (!realpath(sys_p, real_p)) return false;
    return (strstr(real_p, "/usb") != NULL);
}

static bool block_dev_has_partitions(const char *dev_name) {
    char dir_p[256];
    snprintf(dir_p, sizeof(dir_p), "/sys/class/block/%s", dev_name);
    DIR *d = opendir(dir_p);
    if (!d) return false;
    size_t base_len = strlen(dev_name);
    struct dirent *de;
    bool has_part = false;
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, dev_name, base_len) == 0 &&
            isdigit((unsigned char)de->d_name[base_len])) {
            has_part = true;
            break;
        }
    }
    closedir(d);
    return has_part;
}

static uint64_t read_block_size_bytes(const char *dev_name) {
    char p[256], buf[64];
    snprintf(p, sizeof(p), "/sys/class/block/%s/size", dev_name);
    if (!read_file_trim(p, buf, sizeof(buf)) || !buf[0]) return 0;
    unsigned long long sectors = strtoull(buf, NULL, 10);
    return (uint64_t)sectors * 512ULL;
}

static bool probe_blkid(const char *dev_path, char *fs_type, size_t type_sz,
                        char *fs_uuid, size_t uuid_sz,
                        char *label, size_t label_sz,
                        char *usage, size_t usage_sz) {
    fs_type[0] = '\0';
    fs_uuid[0] = '\0';
    label[0] = '\0';
    usage[0] = '\0';

    char *argv[] = { "blkid", "-p", "-o", "export", (char *)dev_path, NULL };
    char out[2048] = {0};
    if (!exec_capture(argv, out, sizeof(out)) || !out[0]) return false;

    char *saveptr = NULL;
    for (char *line = strtok_r(out, "\r\n", &saveptr); line;
         line = strtok_r(NULL, "\r\n", &saveptr)) {
        if (strncmp(line, "TYPE=", 5) == 0) {
            snprintf(fs_type, type_sz, "%s", line + 5);
        } else if (strncmp(line, "UUID=", 5) == 0) {
            snprintf(fs_uuid, uuid_sz, "%s", line + 5);
        } else if (strncmp(line, "LABEL=", 6) == 0) {
            snprintf(label, label_sz, "%s", line + 6);
        } else if (strncmp(line, "USAGE=", 6) == 0) {
            snprintf(usage, usage_sz, "%s", line + 6);
        }
    }
    return fs_type[0] != '\0';
}

/* Vold CheckArgumentHex requires every char to be [0-9a-fA-F:-] */
static void normalize_vold_hex_uuid(const char *raw_uuid, const char *fallback_seed,
                                    char *out, size_t out_sz) {
    if (raw_uuid && raw_uuid[0]) {
        bool valid = true;
        size_t len = strlen(raw_uuid);
        if (len < 4 || len >= out_sz) valid = false;
        for (size_t i = 0; valid && i < len; i++) {
            unsigned char c = (unsigned char)raw_uuid[i];
            if (!(isxdigit(c) || c == '-')) valid = false;
        }
        if (valid) {
            for (size_t i = 0; i < len; i++) {
                out[i] = (char)toupper((unsigned char)raw_uuid[i]);
            }
            out[len] = '\0';
            return;
        }
    }

    /* Deterministic FNV-1a 32-bit fallback formatted as XXXX-XXXX */
    uint32_t h = 2166136261u;
    const char *s = (raw_uuid && raw_uuid[0]) ? raw_uuid : (fallback_seed ? fallback_seed : "usb");
    for (; *s; s++) {
        h ^= (unsigned char)*s;
        h *= 16777619u;
    }
    snprintf(out, out_sz, "%04X-%04X", (unsigned)((h >> 16) & 0xFFFFu), (unsigned)(h & 0xFFFFu));
}

static void sanitize_alias_name(const char *label, const char *uuid, char *out, size_t out_sz) {
    const char *src = (label && label[0]) ? label : uuid;
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 1 < out_sz && j < 64; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '/' || c == '\\' || c < 0x20 || c == 0x7f) {
            out[j++] = '_';
        } else {
            out[j++] = (char)c;
        }
    }
    while (j > 0 && (out[j - 1] == ' ' || out[j - 1] == '.')) j--;
    out[j] = '\0';
    if (!out[0] || strcmp(out, ".") == 0 || strcmp(out, "..") == 0) {
        snprintf(out, out_sz, "%s", uuid);
    }
}

static char *format_volume_json(const usb_volume_t *v) {
    sbuf_t sb;
    sbuf_init(&sb, 512);
    sbuf_append(&sb, "{\"devName\":");
    sbuf_append_json_str(&sb, v->dev_name);
    sbuf_append(&sb, ",\"devPath\":");
    sbuf_append_json_str(&sb, v->dev_path);
    sbuf_append(&sb, ",\"fsUuid\":");
    sbuf_append_json_str(&sb, v->fs_uuid);
    sbuf_append(&sb, ",\"fsType\":");
    sbuf_append_json_str(&sb, v->fs_type);
    sbuf_append(&sb, ",\"label\":");
    sbuf_append_json_str(&sb, v->label);
    sbuf_append(&sb, ",\"mountPath\":");
    sbuf_append_json_str(&sb, v->mount_path);
    sbuf_append(&sb, ",\"linuxAlias\":");
    sbuf_append_json_str(&sb, v->alias_path);
    sbuf_printf(&sb, ",\"readOnly\":%s,\"sizeBytes\":%llu}",
                v->read_only ? "true" : "false",
                (unsigned long long)v->size_bytes);
    return sbuf_detach(&sb);
}

static bool is_dev_ejected_locked(const usb_mgr_t *mgr, const char *dev_name) {
    for (int i = 0; i < mgr->ejected_count; i++) {
        if (strcmp(mgr->ejected_devs[i], dev_name) == 0) return true;
    }
    return false;
}

static void mark_dev_ejected_locked(usb_mgr_t *mgr, const char *dev_name) {
    if (is_dev_ejected_locked(mgr, dev_name)) return;
    if (mgr->ejected_count < USB_MAX_EJECTED) {
        snprintf(mgr->ejected_devs[mgr->ejected_count++], sizeof(mgr->ejected_devs[0]),
                 "%s", dev_name);
    }
}

static void clear_dev_ejected_locked(usb_mgr_t *mgr, const char *dev_name) {
    for (int i = 0; i < mgr->ejected_count; i++) {
        if (strcmp(mgr->ejected_devs[i], dev_name) == 0) {
            for (int j = i + 1; j < mgr->ejected_count; j++) {
                memcpy(mgr->ejected_devs[j - 1], mgr->ejected_devs[j], sizeof(mgr->ejected_devs[0]));
            }
            mgr->ejected_count--;
            return;
        }
    }
}

static void create_linux_alias_symlink(const usb_mgr_t *mgr, const usb_volume_t *v,
                                       char *alias_out, size_t alias_sz) {
    alias_out[0] = '\0';
    if (!mgr->alias_dir[0]) return;
    mkdir_p(mgr->alias_dir, 0755);
    struct group *gr = getgrnam("wheel");
    if (chown(mgr->alias_dir, 1000, gr ? gr->gr_gid : 1000) < 0) {
        /* ignore if non-root test mode */
    }

    char base[96];
    sanitize_alias_name(v->label, v->fs_uuid, base, sizeof(base));
    char candidate[512];
    snprintf(candidate, sizeof(candidate), "%s/%s", mgr->alias_dir, base);

    struct stat st;
    if (lstat(candidate, &st) == 0) {
        if (S_ISLNK(st.st_mode)) {
            unlink(candidate);
        } else {
            /* Existing real directory/mountpoint — append UUID suffix */
            snprintf(candidate, sizeof(candidate), "%s/%s-%s", mgr->alias_dir, base, v->fs_uuid);
            if (lstat(candidate, &st) == 0 && S_ISLNK(st.st_mode)) unlink(candidate);
        }
    }

    if (symlink(v->mount_path, candidate) == 0) {
        snprintf(alias_out, alias_sz, "%.*s", (int)(alias_sz - 1), candidate);
    }
}

static bool mount_usb_filesystem(const char *dev_path, const char *mount_path,
                                 const char *fs_type, bool *read_only_out) {
    *read_only_out = false;
    unsigned long base_flags = MS_NOSUID | MS_NODEV | MS_NOATIME;

    if (strcmp(fs_type, "vfat") == 0) {
        const char *opts = "uid=1000,gid=1023,dmask=0000,fmask=0000,utf8=1";
        if (mount(dev_path, mount_path, "vfat", base_flags, opts) == 0) return true;
        if (mount(dev_path, mount_path, "vfat", base_flags | MS_RDONLY, opts) == 0) {
            *read_only_out = true;
            return true;
        }
        return false;
    }

    if (strcmp(fs_type, "exfat") == 0) {
        const char *opts = "uid=1000,gid=1023,dmask=0000,fmask=0000,iocharset=utf8";
        if (mount(dev_path, mount_path, "exfat", base_flags, opts) == 0) return true;
        if (mount(dev_path, mount_path, "exfat", base_flags | MS_RDONLY, opts) == 0) {
            *read_only_out = true;
            return true;
        }
        /* Fallback to userspace mount.exfat-fuse if kernel lacks CONFIG_EXFAT_FS */
        char *argv[] = {
            "mount", "-t", "exfat-fuse", "-o",
            "rw,nosuid,nodev,uid=1000,gid=1023,umask=0000",
            (char *)dev_path, (char *)mount_path, NULL
        };
        return exec_quiet(argv);
    }

    if (strcmp(fs_type, "ntfs") == 0 || strcmp(fs_type, "ntfs3") == 0) {
        const char *opts = "uid=1000,gid=1023,dmask=0000,fmask=0000,iocharset=utf8";
        if (mount(dev_path, mount_path, "ntfs3", base_flags, opts) == 0) return true;
        if (mount(dev_path, mount_path, "ntfs3", base_flags | MS_RDONLY, opts) == 0) {
            *read_only_out = true;
            return true;
        }
        /* Fallback to ntfs-3g if installed */
        char *argv[] = {
            "ntfs-3g", "-o", "rw,nosuid,nodev,uid=1000,gid=1023,umask=0000",
            (char *)dev_path, (char *)mount_path, NULL
        };
        if (exec_quiet(argv)) return true;
        char *argv_ro[] = {
            "ntfs-3g", "-o", "ro,nosuid,nodev,uid=1000,gid=1023,umask=0000",
            (char *)dev_path, (char *)mount_path, NULL
        };
        if (exec_quiet(argv_ro)) {
            *read_only_out = true;
            return true;
        }
        return false;
    }

    if (strcmp(fs_type, "ext4") == 0 || strcmp(fs_type, "ext3") == 0 ||
        strcmp(fs_type, "ext2") == 0 || strcmp(fs_type, "f2fs") == 0 ||
        strcmp(fs_type, "btrfs") == 0) {
        if (mount(dev_path, mount_path, fs_type, base_flags, NULL) == 0) return true;
        if (mount(dev_path, mount_path, fs_type, base_flags | MS_RDONLY, NULL) == 0) {
            *read_only_out = true;
            return true;
        }
        return false;
    }

    return false;
}

static void handle_block_add(usb_mgr_t *mgr, const char *dev_name) {
    if (!mgr->enable_storage || !is_usb_block_device(dev_name)) return;
    if (block_dev_has_partitions(dev_name)) return;

    char dev_path[96];
    snprintf(dev_path, sizeof(dev_path), "/dev/%s", dev_name);
    struct stat dev_st;
    if (stat(dev_path, &dev_st) < 0 || !S_ISBLK(dev_st.st_mode)) return;

    pthread_mutex_lock(&mgr->vol_lock);
    if (is_dev_ejected_locked(mgr, dev_name)) {
        pthread_mutex_unlock(&mgr->vol_lock);
        return;
    }
    for (int i = 0; i < USB_MAX_VOLUMES; i++) {
        if (mgr->volumes[i].active && strcmp(mgr->volumes[i].dev_name, dev_name) == 0) {
            pthread_mutex_unlock(&mgr->vol_lock);
            return;
        }
    }
    pthread_mutex_unlock(&mgr->vol_lock);

    char fs_type[32], raw_uuid[128], label[128], usage[32];
    if (!probe_blkid(dev_path, fs_type, sizeof(fs_type), raw_uuid, sizeof(raw_uuid),
                     label, sizeof(label), usage, sizeof(usage))) {
        return;
    }
    if (usage[0] && strcmp(usage, "filesystem") != 0) return;

    char seed[192];
    snprintf(seed, sizeof(seed), "%s:%s:%s", dev_name, fs_type, label);
    char fs_uuid[64];
    normalize_vold_hex_uuid(raw_uuid, seed, fs_uuid, sizeof(fs_uuid));

    /* Deduplicate UUID if two identical FAT drives are plugged in at once */
    pthread_mutex_lock(&mgr->vol_lock);
    bool uuid_dup = false;
    for (int i = 0; i < USB_MAX_VOLUMES; i++) {
        if (mgr->volumes[i].active && strcmp(mgr->volumes[i].fs_uuid, fs_uuid) == 0) {
            uuid_dup = true;
            break;
        }
    }
    pthread_mutex_unlock(&mgr->vol_lock);
    if (uuid_dup) {
        normalize_vold_hex_uuid(NULL, seed, fs_uuid, sizeof(fs_uuid));
    }

    char mount_path[512];
    snprintf(mount_path, sizeof(mount_path), "%s/%s", mgr->storage_dir, fs_uuid);
    if (!mkdir_p(mount_path, 0775)) return;

    bool read_only = false;
    bool is_bind = false;
    char orig_mount[512] = {0};

    if (find_existing_mount_for_dev(dev_st.st_rdev, mgr->storage_dir,
                                    orig_mount, sizeof(orig_mount))) {
        if (mount(orig_mount, mount_path, NULL, MS_BIND, NULL) < 0) {
            rmdir(mount_path);
            return;
        }
        is_bind = true;
    } else {
        if (!mount_usb_filesystem(dev_path, mount_path, fs_type, &read_only)) {
            fprintf(stderr, "[robot-usb-mgr] failed to mount %s (%s) at %s: %s\n",
                    dev_path, fs_type, mount_path, strerror(errno));
            rmdir(mount_path);
            return;
        }
    }

    usb_volume_t vol;
    memset(&vol, 0, sizeof(vol));
    vol.active = true;
    snprintf(vol.dev_name, sizeof(vol.dev_name), "%s", dev_name);
    snprintf(vol.dev_path, sizeof(vol.dev_path), "%s", dev_path);
    snprintf(vol.fs_uuid, sizeof(vol.fs_uuid), "%s", fs_uuid);
    snprintf(vol.fs_type, sizeof(vol.fs_type), "%s", fs_type);
    snprintf(vol.label, sizeof(vol.label), "%s", label[0] ? label : "USB Drive");
    snprintf(vol.mount_path, sizeof(vol.mount_path), "%s", mount_path);
    snprintf(vol.orig_mount, sizeof(vol.orig_mount), "%s", orig_mount);
    vol.is_bind_mount = is_bind;
    vol.read_only = read_only;
    vol.size_bytes = read_block_size_bytes(dev_name);

    create_linux_alias_symlink(mgr, &vol, vol.alias_path, sizeof(vol.alias_path));

    pthread_mutex_lock(&mgr->vol_lock);
    int slot = -1;
    for (int i = 0; i < USB_MAX_VOLUMES; i++) {
        if (!mgr->volumes[i].active) { slot = i; break; }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&mgr->vol_lock);
        (void)umount2(mount_path, MNT_DETACH);
        if (vol.alias_path[0]) unlink(vol.alias_path);
        rmdir(mount_path);
        return;
    }
    mgr->volumes[slot] = vol;
    pthread_mutex_unlock(&mgr->vol_lock);

    fprintf(stderr, "[robot-usb-mgr] mounted shared USB storage %s (%s, uuid=%s, label='%s') at %s%s\n",
            vol.dev_path, vol.fs_type, vol.fs_uuid, vol.label, vol.mount_path,
            vol.read_only ? " [ro]" : " [rw]");

    char *vj = format_volume_json(&vol);
    sbuf_t ev;
    sbuf_init(&ev, strlen(vj) + 64);
    sbuf_printf(&ev, "{\"event\":\"usb_storage_added\",\"volume\":%s}", vj);
    broadcast_event(mgr, USB_TOPIC_STORAGE, ev.data);
    sbuf_free(&ev);
    free(vj);
}

static bool unmount_volume_entry(usb_mgr_t *mgr, int slot, bool user_eject) {
    usb_volume_t vol;
    pthread_mutex_lock(&mgr->vol_lock);
    if (slot < 0 || slot >= USB_MAX_VOLUMES || !mgr->volumes[slot].active) {
        pthread_mutex_unlock(&mgr->vol_lock);
        return false;
    }
    vol = mgr->volumes[slot];
    mgr->volumes[slot].active = false;
    if (user_eject) {
        mark_dev_ejected_locked(mgr, vol.dev_name);
    } else {
        clear_dev_ejected_locked(mgr, vol.dev_name);
    }
    pthread_mutex_unlock(&mgr->vol_lock);

    if (user_eject) sync();

    if (vol.alias_path[0]) unlink(vol.alias_path);
    if (umount2(vol.mount_path, 0) < 0) {
        (void)umount2(vol.mount_path, MNT_DETACH);
    }
    if (user_eject && vol.is_bind_mount && vol.orig_mount[0]) {
        if (umount2(vol.orig_mount, 0) < 0) {
            (void)umount2(vol.orig_mount, MNT_DETACH);
        }
    }
    rmdir(vol.mount_path);

    fprintf(stderr, "[robot-usb-mgr] unmounted shared USB storage %s (uuid=%s, %s)\n",
            vol.dev_path, vol.fs_uuid, user_eject ? "ejected" : "removed");

    char *vj = format_volume_json(&vol);
    sbuf_t ev;
    sbuf_init(&ev, strlen(vj) + 96);
    sbuf_printf(&ev, "{\"event\":\"usb_storage_removed\",\"ejected\":%s,\"volume\":%s}",
                user_eject ? "true" : "false", vj);
    broadcast_event(mgr, USB_TOPIC_STORAGE, ev.data);
    sbuf_free(&ev);
    free(vj);
    return true;
}

static void handle_block_remove(usb_mgr_t *mgr, const char *dev_name) {
    pthread_mutex_lock(&mgr->vol_lock);
    clear_dev_ejected_locked(mgr, dev_name);
    int found = -1;
    for (int i = 0; i < USB_MAX_VOLUMES; i++) {
        if (mgr->volumes[i].active && strcmp(mgr->volumes[i].dev_name, dev_name) == 0) {
            found = i;
            break;
        }
    }
    pthread_mutex_unlock(&mgr->vol_lock);

    if (found >= 0) {
        unmount_volume_entry(mgr, found, false);
    }
}

static bool eject_volume_by_key(usb_mgr_t *mgr, const char *fs_uuid, const char *dev_name) {
    pthread_mutex_lock(&mgr->vol_lock);
    int found = -1;
    for (int i = 0; i < USB_MAX_VOLUMES; i++) {
        if (!mgr->volumes[i].active) continue;
        if ((fs_uuid && fs_uuid[0] && strcasecmp(mgr->volumes[i].fs_uuid, fs_uuid) == 0) ||
            (dev_name && dev_name[0] && strcmp(mgr->volumes[i].dev_name, dev_name) == 0)) {
            found = i;
            break;
        }
    }
    pthread_mutex_unlock(&mgr->vol_lock);
    if (found < 0) return false;
    return unmount_volume_entry(mgr, found, true);
}

static void scan_existing_usb_block_devices(usb_mgr_t *mgr) {
    if (!mgr->enable_storage) return;
    DIR *d = opendir("/sys/class/block");
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        handle_block_add(mgr, de->d_name);
    }
    closedir(d);
}

/* =========================================================================
 * Netlink UEvent + UDC sysfs EPOLLPRI Monitor Thread
 * ========================================================================= */
static void refresh_and_broadcast_port(usb_mgr_t *mgr) {
    usb_port_state_t cur;
    probe_port_state(mgr, &cur);

    bool changed = false;
    pthread_mutex_lock(&mgr->port_lock);
    if (memcmp(&mgr->port, &cur, sizeof(cur)) != 0) {
        mgr->port = cur;
        changed = true;
    }
    pthread_mutex_unlock(&mgr->port_lock);

    if (changed) {
        char *ev = format_port_event(&cur);
        broadcast_event(mgr, USB_TOPIC_PORT, ev);
        free(ev);
    }
}

static void parse_uevent_msg(usb_mgr_t *mgr, const char *buf, ssize_t len) {
    const char *action = NULL;
    const char *subsystem = NULL;
    const char *devname = NULL;

    ssize_t off = 0;
    while (off < len) {
        const char *kv = buf + off;
        size_t slen = strnlen(kv, (size_t)(len - off));
        if (strncmp(kv, "ACTION=", 7) == 0) action = kv + 7;
        else if (strncmp(kv, "SUBSYSTEM=", 10) == 0) subsystem = kv + 10;
        else if (strncmp(kv, "DEVNAME=", 8) == 0) devname = kv + 8;
        off += (ssize_t)slen + 1;
    }

    if (!subsystem || !action) return;

    if (strcmp(subsystem, "block") == 0 && devname && devname[0]) {
        const char *bn = strrchr(devname, '/');
        const char *name = bn ? bn + 1 : devname;
        if (strcmp(action, "add") == 0 || strcmp(action, "change") == 0) {
            handle_block_add(mgr, name);
        } else if (strcmp(action, "remove") == 0) {
            handle_block_remove(mgr, name);
        }
    } else if (strcmp(subsystem, "typec") == 0 ||
               strcmp(subsystem, "udc") == 0 ||
               strcmp(subsystem, "usb_role") == 0 ||
               strcmp(subsystem, "usb") == 0) {
        refresh_and_broadcast_port(mgr);
    }
}

static int open_udc_state_fd(const usb_mgr_t *mgr) {
    if (!mgr->udc_name[0]) return -1;
    char p[256];
    snprintf(p, sizeof(p), "/sys/class/udc/%s/state", mgr->udc_name);
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        char dummy[64];
        ssize_t r = read(fd, dummy, sizeof(dummy));
        (void)r;
    }
    return fd;
}

static void *monitor_thread_main(void *arg) {
    usb_mgr_t *mgr = arg;

    int nl_fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
    if (nl_fd >= 0) {
        struct sockaddr_nl sa;
        memset(&sa, 0, sizeof(sa));
        sa.nl_family = AF_NETLINK;
        sa.nl_pid = (uint32_t)getpid();
        sa.nl_groups = 1; /* kernel uevents */
        int rcvbuf = 256 * 1024;
        setsockopt(nl_fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
        if (bind(nl_fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
            close(nl_fd);
            nl_fd = -1;
        }
    }

    int udc_fd = open_udc_state_fd(mgr);
    int ep_fd = epoll_create1(EPOLL_CLOEXEC);
    if (ep_fd >= 0) {
        if (nl_fd >= 0) {
            struct epoll_event ev = { .events = EPOLLIN, .data.fd = nl_fd };
            epoll_ctl(ep_fd, EPOLL_CTL_ADD, nl_fd, &ev);
        }
        if (udc_fd >= 0) {
            struct epoll_event ev = { .events = EPOLLPRI | EPOLLERR, .data.fd = udc_fd };
            epoll_ctl(ep_fd, EPOLL_CTL_ADD, udc_fd, &ev);
        }
    }

    char ubuf[4096];
    int tick = 0;
    while (!mgr->stop_requested) {
        if (ep_fd >= 0) {
            struct epoll_event events[8];
            int n = epoll_wait(ep_fd, events, 8, 500);
            for (int i = 0; i < n; i++) {
                if (events[i].data.fd == nl_fd) {
                    for (;;) {
                        ssize_t r = recv(nl_fd, ubuf, sizeof(ubuf) - 1, 0);
                        if (r <= 0) break;
                        ubuf[r] = '\0';
                        parse_uevent_msg(mgr, ubuf, r);
                    }
                } else if (events[i].data.fd == udc_fd) {
                    char dummy[64];
                    lseek(udc_fd, 0, SEEK_SET);
                    ssize_t r = read(udc_fd, dummy, sizeof(dummy));
                    (void)r;
                    refresh_and_broadcast_port(mgr);
                }
            }
        } else {
            usleep(500000);
        }

        /* Periodic lightweight port poll (every 2s) + deferred FFS auto-reconcile */
        if (++tick >= 4) {
            tick = 0;
            refresh_and_broadcast_port(mgr);

            if (mgr->enable_gadget) {
                pthread_mutex_lock(&mgr->port_lock);
                bool host = strcmp(mgr->port.data_role, "host") == 0;
                pthread_mutex_unlock(&mgr->port_lock);
                if (host) continue;

                pthread_mutex_lock(&mgr->gadget_lock);
                uint64_t want = mgr->desired_android_functions;
                uint64_t cur = mgr->android_functions;
                /* ffs_closed() can unregister the entire gadget without changing
                 * the function links or Android's requested function mask. */
                char bound_udc[64];
                bool unbound = read_gadget_udc(mgr, bound_udc, sizeof(bound_udc)) && !bound_udc[0];
                pthread_mutex_unlock(&mgr->gadget_lock);
                bool pending_adb = ((want & USB_FUNC_ADB) && !(cur & USB_FUNC_ADB) && ffs_is_ready(mgr, "adb"));
                bool pending_mtp = ((want & USB_FUNC_MTP) && !(cur & USB_FUNC_MTP) && ffs_is_ready(mgr, "mtp"));
                bool pending_ptp = ((want & USB_FUNC_PTP) && !(cur & USB_FUNC_PTP) && ffs_is_ready(mgr, "ptp"));
                if (unbound || pending_adb || pending_mtp || pending_ptp) {
                    fprintf(stderr, "[robot-usb-mgr] %s, reconciling functions=0x%llx\n",
                            unbound ? "UDC unbound" : "deferred FFS endpoint ready",
                            (unsigned long long)want);
                    (void)apply_gadget_functions(mgr, want, 500, GADGET_RECONCILE, NULL, 0);
                }
            }
        }
    }

    if (ep_fd >= 0) close(ep_fd);
    if (udc_fd >= 0) close(udc_fd);
    if (nl_fd >= 0) close(nl_fd);
    return NULL;
}

/* =========================================================================
 * Client JSON Command Dispatcher
 * ========================================================================= */
static void handle_client_cmd(usb_mgr_t *mgr, usb_client_t *c, int64_t id,
                              const char *cmd, const char *req_json) {
    if (strcmp(cmd, "ping") == 0) {
        send_ok(c, id, "\"pong\":true,\"service\":\"robot-usb-mgr\",\"version\":\"1.0.0\"");
        return;
    }

    if (strcmp(cmd, "subscribe") == 0) {
        uint32_t mask = 0;
        const char *topics_v = json_obj_find_val(req_json, "topics");
        if (topics_v && *topics_v == '[') {
            if (json_array_contains(topics_v, "gadget"))  mask |= USB_TOPIC_GADGET;
            if (json_array_contains(topics_v, "port"))    mask |= USB_TOPIC_PORT;
            if (json_array_contains(topics_v, "storage")) mask |= USB_TOPIC_STORAGE;
        } else {
            mask = USB_TOPIC_ALL;
        }
        c->topics = mask;
        send_ok(c, id, NULL);

        /* Immediately push current port & mounted storage snapshots to new subscriber */
        if (mask & USB_TOPIC_PORT) {
            usb_port_state_t pst;
            probe_port_state(mgr, &pst);
            pthread_mutex_lock(&mgr->port_lock);
            mgr->port = pst;
            pthread_mutex_unlock(&mgr->port_lock);
            char *ev = format_port_event(&pst);
            send_line(c, ev);
            free(ev);
        }
        if (mask & USB_TOPIC_STORAGE) {
            pthread_mutex_lock(&mgr->vol_lock);
            for (int i = 0; i < USB_MAX_VOLUMES; i++) {
                if (!mgr->volumes[i].active) continue;
                char *vj = format_volume_json(&mgr->volumes[i]);
                sbuf_t ev;
                sbuf_init(&ev, strlen(vj) + 64);
                sbuf_printf(&ev, "{\"event\":\"usb_storage_added\",\"volume\":%s}", vj);
                send_line(c, ev.data);
                sbuf_free(&ev);
                free(vj);
            }
            pthread_mutex_unlock(&mgr->vol_lock);
        }
        return;
    }

    if (strcmp(cmd, "usb_gadget_get") == 0) {
        usb_port_state_t pst;
        probe_port_state(mgr, &pst);
        pthread_mutex_lock(&mgr->port_lock);
        mgr->port = pst;
        pthread_mutex_unlock(&mgr->port_lock);

        pthread_mutex_lock(&mgr->gadget_lock);
        if (mgr->enable_gadget) sync_linked_flags_from_sysfs(mgr);
        char *fields = format_gadget_fields(mgr);
        pthread_mutex_unlock(&mgr->gadget_lock);
        send_ok(c, id, fields);
        free(fields);
        return;
    }

    if (strcmp(cmd, "usb_gadget_set") == 0) {
        int64_t funcs_i64 = 0;
        int timeout_ms = 2000;
        if (!json_get_int64(req_json, "functions", &funcs_i64) || funcs_i64 < 0) {
            send_err(c, id, "missing or invalid functions bitmask");
            return;
        }
        json_get_int(req_json, "timeoutMs", &timeout_ms);

        char err_buf[160] = {0};
        if (apply_gadget_functions(mgr, (uint64_t)funcs_i64, timeout_ms, GADGET_SET,
                                   err_buf, sizeof(err_buf))) {
            pthread_mutex_lock(&mgr->gadget_lock);
            char *fields = format_gadget_fields(mgr);
            pthread_mutex_unlock(&mgr->gadget_lock);
            send_ok(c, id, fields);
            free(fields);
        } else {
            send_err(c, id, err_buf[0] ? err_buf : "failed to apply USB gadget functions");
        }
        return;
    }

    if (strcmp(cmd, "usb_gadget_reset") == 0) {
        pthread_mutex_lock(&mgr->gadget_lock);
        uint64_t cur_funcs = mgr->android_functions;
        pthread_mutex_unlock(&mgr->gadget_lock);

        char err_buf[160] = {0};
        if (apply_gadget_functions(mgr, cur_funcs, 1500, GADGET_RESET, err_buf, sizeof(err_buf))) {
            send_ok(c, id, NULL);
        } else {
            send_err(c, id, err_buf[0] ? err_buf : "USB gadget reset failed");
        }
        return;
    }

    if (strcmp(cmd, "usb_port_get") == 0) {
        usb_port_state_t pst;
        probe_port_state(mgr, &pst);
        pthread_mutex_lock(&mgr->port_lock);
        mgr->port = pst;
        pthread_mutex_unlock(&mgr->port_lock);
        char *fields = format_port_fields(&pst);
        send_ok(c, id, fields);
        free(fields);
        return;
    }

    if (strcmp(cmd, "usb_port_switch_role") == 0) {
        char port_name[32] = "port0";
        char role_type[32] = {0};
        char role_val[32] = {0};
        json_get_string(req_json, "portName", port_name, sizeof(port_name));
        json_get_string(req_json, "roleType", role_type, sizeof(role_type));
        json_get_string(req_json, "role", role_val, sizeof(role_val));

        const char *sys_node = NULL;
        if (strcmp(role_type, "data") == 0 &&
            (strcmp(role_val, "host") == 0 || strcmp(role_val, "device") == 0)) {
            sys_node = "data_role";
        } else if (strcmp(role_type, "power") == 0 &&
                   (strcmp(role_val, "source") == 0 || strcmp(role_val, "sink") == 0)) {
            sys_node = "power_role";
        } else if (strcmp(role_type, "mode") == 0 &&
                   (strcmp(role_val, "sink") == 0 || strcmp(role_val, "source") == 0 ||
                    strcmp(role_val, "dual") == 0)) {
            sys_node = "port_type";
        } else {
            send_err(c, id, "invalid roleType or role");
            return;
        }

        /* Reject path traversal in portName */
        if (strstr(port_name, "/") || strstr(port_name, "..")) {
            send_err(c, id, "invalid portName");
            return;
        }
        char p[256];
        snprintf(p, sizeof(p), "/sys/class/typec/%s/%s", port_name, sys_node);
        if (write_file_str(p, role_val)) {
            refresh_and_broadcast_port(mgr);
            send_ok(c, id, NULL);
        } else {
            send_err(c, id, strerror(errno));
        }
        return;
    }

    if (strcmp(cmd, "usb_storage_list") == 0) {
        sbuf_t sb;
        sbuf_init(&sb, 512);
        sbuf_append(&sb, "\"storageRoot\":");
        sbuf_append_json_str(&sb, mgr->storage_dir);
        sbuf_append(&sb, ",\"volumes\":[");
        bool first = true;
        pthread_mutex_lock(&mgr->vol_lock);
        for (int i = 0; i < USB_MAX_VOLUMES; i++) {
            if (!mgr->volumes[i].active) continue;
            if (!first) sbuf_append_char(&sb, ',');
            first = false;
            char *vj = format_volume_json(&mgr->volumes[i]);
            sbuf_append(&sb, vj);
            free(vj);
        }
        pthread_mutex_unlock(&mgr->vol_lock);
        sbuf_append_char(&sb, ']');
        send_ok(c, id, sb.data);
        sbuf_free(&sb);
        return;
    }

    if (strcmp(cmd, "usb_storage_rescan") == 0) {
        scan_existing_usb_block_devices(mgr);
        send_ok(c, id, NULL);
        return;
    }

    if (strcmp(cmd, "usb_storage_eject") == 0) {
        char fs_uuid[64] = {0}, dev_name[64] = {0};
        json_get_string(req_json, "fsUuid", fs_uuid, sizeof(fs_uuid));
        json_get_string(req_json, "devName", dev_name, sizeof(dev_name));
        if (!fs_uuid[0] && !dev_name[0]) {
            send_err(c, id, "missing fsUuid or devName");
            return;
        }
        if (eject_volume_by_key(mgr, fs_uuid, dev_name)) {
            send_ok(c, id, NULL);
        } else {
            send_err(c, id, "volume not found");
        }
        return;
    }

    send_err(c, id, "unknown usb command");
}

static void *client_thread_main(void *arg) {
    usb_client_t *c = arg;
    usb_mgr_t *mgr = c->mgr;
    char *buf = malloc(USB_MAX_LINE);
    if (!buf) goto cleanup;

    size_t len = 0;
    while (!mgr->stop_requested && !c->closed) {
        struct pollfd pfd = { .fd = c->fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, 250);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
        if (!(pfd.revents & POLLIN)) continue;

        if (len + 1 >= USB_MAX_LINE) {
            send_err(c, 0, "line too long");
            break;
        }
        ssize_t n = recv(c->fd, buf + len, USB_MAX_LINE - 1 - len, 0);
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
            const char *p = json_skip_ws(start);
            if (*p == '{') {
                int64_t id = 0;
                json_get_int64(p, "id", &id);
                char cmd[64] = {0};
                if (json_get_string(p, "cmd", cmd, sizeof(cmd)) && cmd[0]) {
                    handle_client_cmd(mgr, c, id, cmd, p);
                } else {
                    send_err(c, id, "missing cmd");
                }
            } else if (*p) {
                send_err(c, 0, "expected json object");
            }
            start = nl + 1;
        }
        size_t rem = len - (size_t)(start - buf);
        if (rem > 0 && start != buf) memmove(buf, start, rem);
        len = rem;
        buf[len] = '\0';
    }
    free(buf);

cleanup:
    pthread_mutex_lock(&mgr->clients_lock);
    pthread_mutex_lock(&c->write_lock);
    c->closed = true;
    c->active = false;
    if (c->fd >= 0) {
        close(c->fd);
        c->fd = -1;
    }
    pthread_mutex_unlock(&c->write_lock);
    for (int i = 0; i < USB_MAX_CLIENTS; i++) {
        if (mgr->clients[i] == c) {
            mgr->clients[i] = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&mgr->clients_lock);

    pthread_mutex_destroy(&c->write_lock);
    free(c);
    return NULL;
}

static bool peer_uid_allowed(uid_t uid) {
    /* root (0), Android system / host hcg (1000), or daemon owner */
    return (uid == 0 || uid == 1000 || uid == getuid());
}

static void accept_client(usb_mgr_t *mgr) {
    int cfd = accept4(mgr->listen_fd, NULL, NULL, SOCK_CLOEXEC);
    if (cfd < 0) return;

    struct ucred cred;
    socklen_t clen = sizeof(cred);
    memset(&cred, 0, sizeof(cred));
    if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) < 0 ||
        !peer_uid_allowed(cred.uid)) {
        fprintf(stderr, "[robot-usb-mgr] rejected uid=%u pid=%d\n",
                (unsigned)cred.uid, (int)cred.pid);
        close(cfd);
        return;
    }

    struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    usb_client_t *cl = calloc(1, sizeof(*cl));
    if (!cl) { close(cfd); return; }
    cl->mgr = mgr;
    cl->fd = cfd;
    cl->peer_uid = cred.uid;
    cl->peer_pid = cred.pid;
    cl->active = true;
    pthread_mutex_init(&cl->write_lock, NULL);

    pthread_mutex_lock(&mgr->clients_lock);
    int slot = -1;
    for (int i = 0; i < USB_MAX_CLIENTS; i++) {
        if (!mgr->clients[i]) { slot = i; break; }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&mgr->clients_lock);
        pthread_mutex_destroy(&cl->write_lock);
        free(cl);
        close(cfd);
        return;
    }
    cl->client_id = ++mgr->next_client_id;
    mgr->clients[slot] = cl;
    pthread_mutex_unlock(&mgr->clients_lock);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&cl->thread, &attr, client_thread_main, cl) != 0) {
        pthread_attr_destroy(&attr);
        pthread_mutex_lock(&mgr->clients_lock);
        mgr->clients[slot] = NULL;
        pthread_mutex_unlock(&mgr->clients_lock);
        pthread_mutex_destroy(&cl->write_lock);
        free(cl);
        close(cfd);
        return;
    }
    pthread_attr_destroy(&attr);
}

static void usage(const char *argv0) {
    fprintf(stderr,
            "Usage: %s [--socket PATH] [--gadget-dir PATH] [--ffs-dir PATH] "
            "[--storage-dir PATH] [--alias-dir PATH] [--no-gadget] [--no-storage]\n",
            argv0);
}

int main(int argc, char **argv) {
    usb_mgr_t mgr;
    memset(&mgr, 0, sizeof(mgr));
    snprintf(mgr.sock_path, sizeof(mgr.sock_path), "%s", DEFAULT_SOCK_PATH);
    snprintf(mgr.gadget_dir, sizeof(mgr.gadget_dir), "%s", DEFAULT_GADGET_DIR);
    snprintf(mgr.ffs_dir, sizeof(mgr.ffs_dir), "%s", DEFAULT_FFS_DIR);
    snprintf(mgr.storage_dir, sizeof(mgr.storage_dir), "%s", DEFAULT_STORAGE_DIR);
    snprintf(mgr.alias_dir, sizeof(mgr.alias_dir), "%s", DEFAULT_ALIAS_DIR);
    mgr.enable_gadget = true;
    mgr.enable_storage = true;
    mgr.listen_fd = -1;

    for (int i = 1; i < argc; i++) {
        if ((strcmp(argv[i], "--socket") == 0 || strcmp(argv[i], "-s") == 0) && i + 1 < argc) {
            snprintf(mgr.sock_path, sizeof(mgr.sock_path), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--gadget-dir") == 0 && i + 1 < argc) {
            snprintf(mgr.gadget_dir, sizeof(mgr.gadget_dir), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--ffs-dir") == 0 && i + 1 < argc) {
            snprintf(mgr.ffs_dir, sizeof(mgr.ffs_dir), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--storage-dir") == 0 && i + 1 < argc) {
            snprintf(mgr.storage_dir, sizeof(mgr.storage_dir), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--alias-dir") == 0 && i + 1 < argc) {
            snprintf(mgr.alias_dir, sizeof(mgr.alias_dir), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--no-gadget") == 0) {
            mgr.enable_gadget = false;
        } else if (strcmp(argv[i], "--no-storage") == 0) {
            mgr.enable_storage = false;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            usage(argv[0]);
            return 2;
        }
    }

    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    pthread_mutex_init(&mgr.clients_lock, NULL);
    pthread_mutex_init(&mgr.gadget_lock, NULL);
    pthread_mutex_init(&mgr.port_lock, NULL);
    pthread_mutex_init(&mgr.vol_lock, NULL);

    /* Ensure parent directory for socket exists */
    char sock_dir[256];
    snprintf(sock_dir, sizeof(sock_dir), "%s", mgr.sock_path);
    char *slash = strrchr(sock_dir, '/');
    if (slash && slash != sock_dir) {
        *slash = '\0';
        mkdir_p(sock_dir, 0755);
    }

    if (mgr.enable_gadget) {
        setup_gadget_infrastructure(&mgr);
    }
    if (mgr.enable_storage) {
        ensure_shared_mount_root(mgr.storage_dir);
    }

    probe_port_state(&mgr, &mgr.port);

    /* Bind AF_UNIX SOCK_STREAM control socket */
    unlink(mgr.sock_path);
    mgr.listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (mgr.listen_fd < 0) {
        fprintf(stderr, "[robot-usb-mgr] socket() failed: %s\n", strerror(errno));
        return 1;
    }

    struct sockaddr_un un;
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    size_t sock_len = strlen(mgr.sock_path);
    if (sock_len >= sizeof(un.sun_path)) {
        fprintf(stderr, "[robot-usb-mgr] socket path too long\n");
        close(mgr.listen_fd);
        return 1;
    }
    memcpy(un.sun_path, mgr.sock_path, sock_len + 1);
    if (bind(mgr.listen_fd, (struct sockaddr *)&un, sizeof(un)) < 0) {
        fprintf(stderr, "[robot-usb-mgr] bind(%s) failed: %s\n", mgr.sock_path, strerror(errno));
        close(mgr.listen_fd);
        return 1;
    }
    chmod(mgr.sock_path, 0666);

    if (listen(mgr.listen_fd, 16) < 0) {
        fprintf(stderr, "[robot-usb-mgr] listen(%s) failed: %s\n", mgr.sock_path, strerror(errno));
        close(mgr.listen_fd);
        unlink(mgr.sock_path);
        return 1;
    }

    struct stat sst;
    if (stat(mgr.sock_path, &sst) == 0) {
        mgr.sock_ino = sst.st_ino;
        mgr.sock_dev = sst.st_dev;
        mgr.has_sock_stat = true;
    }

    /* Scan already-plugged USB drives before starting live monitor */
    scan_existing_usb_block_devices(&mgr);

    if (pthread_create(&mgr.mon_thread, NULL, monitor_thread_main, &mgr) == 0) {
        mgr.mon_running = true;
    }

    fprintf(stderr, "[robot-usb-mgr] listening on %s (udc=%s, storage=%s)\n",
            mgr.sock_path, mgr.udc_name[0] ? mgr.udc_name : "none", mgr.storage_dir);
    sd_notify(0, "READY=1");

    while (!g_stop_sig && !mgr.stop_requested) {
        struct pollfd pfd = { .fd = mgr.listen_fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, 250);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr > 0 && (pfd.revents & POLLIN)) {
            accept_client(&mgr);
        }
    }

    mgr.stop_requested = true;
    sd_notify(0, "STOPPING=1");

    if (mgr.mon_running) {
        pthread_join(mgr.mon_thread, NULL);
    }

    /* Disconnect active clients */
    pthread_mutex_lock(&mgr.clients_lock);
    for (int i = 0; i < USB_MAX_CLIENTS; i++) {
        usb_client_t *cl = mgr.clients[i];
        if (cl && cl->fd >= 0) {
            cl->closed = true;
            shutdown(cl->fd, SHUT_RDWR);
        }
    }
    pthread_mutex_unlock(&mgr.clients_lock);

    for (int step = 0; step < 20; step++) {
        bool any = false;
        pthread_mutex_lock(&mgr.clients_lock);
        for (int i = 0; i < USB_MAX_CLIENTS; i++) {
            if (mgr.clients[i]) { any = true; break; }
        }
        pthread_mutex_unlock(&mgr.clients_lock);
        if (!any) break;
        usleep(50000);
    }

    /* Cleanly tear down host tethering NAT if active (keep RNDIS SSH intact) */
    if (mgr.tethering_enabled) {
        set_usb_tethering_nat(&mgr, false);
    }

    close(mgr.listen_fd);
    if (mgr.has_sock_stat) {
        struct stat cur;
        if (stat(mgr.sock_path, &cur) == 0 &&
            cur.st_ino == mgr.sock_ino && cur.st_dev == mgr.sock_dev) {
            unlink(mgr.sock_path);
        }
    }
    return 0;
}
