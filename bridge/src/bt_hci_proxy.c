/*
 * robot-bt-hci — Mainline Linux Bluetooth HCI_CHANNEL_USER Proxy for Waydroid
 *
 * Linux 7.4 restricts socket(AF_BLUETOOTH, ...) to init_net (net/bluetooth/af_bluetooth.c),
 * so processes inside a Waydroid LXC network namespace cannot bind HCI_CHANNEL_USER directly.
 * This lightweight root helper runs in host init_net, listens on /run/robot-bridge/bt-hci.sock
 * (AF_UNIX, SOCK_SEQPACKET, 0666, SO_PEERCRED uid 0/1000/1002), and relays 1:1 H4 HCI packets
 * between Android's IBluetoothHci AIDL HAL and host hci0 (Qualcomm BT 6.0 on blanc).
 */

#include <errno.h>
#include <fcntl.h>
#include <linux/rfkill.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <systemd/sd-bus.h>
#include <systemd/sd-daemon.h>
#include <unistd.h>

/* Kernel Bluetooth HCI ABI definitions (linux/net/bluetooth/hci_sock.h) */
#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31
#endif
#define BTPROTO_HCI       1
#define HCI_CHANNEL_USER  1
#define HCIDEVDOWN        _IOW('H', 202, int)

struct sockaddr_hci {
    sa_family_t    hci_family;
    unsigned short hci_dev;
    unsigned short hci_channel;
};

#define HCI_MAX_PKT_SIZE 4096

static volatile sig_atomic_t g_stop = 0;
static bool g_masked_bt_unit = false;

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static bool peer_allowed(uid_t uid) {
    /* root (0), Android system / host hcg (1000), Android bluetooth (1002) */
    return (uid == 0 || uid == 1000 || uid == 1002);
}

static bool systemd_get_unit_state(sd_bus *bus, const char *unit,
                                   char *load_out, size_t load_sz,
                                   char *active_out, size_t active_sz) {
    if (load_out && load_sz > 0) load_out[0] = '\0';
    if (active_out && active_sz > 0) active_out[0] = '\0';
    if (!bus || !unit) return false;

    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    char unit_path[256] = {0};
    bool ok = false;
    if (sd_bus_call_method(bus,
                           "org.freedesktop.systemd1",
                           "/org/freedesktop/systemd1",
                           "org.freedesktop.systemd1.Manager",
                           "LoadUnit", &err, &reply, "s", unit) >= 0 && reply) {
        const char *p = NULL;
        if (sd_bus_message_read(reply, "o", &p) >= 0 && p && p[0]) {
            snprintf(unit_path, sizeof(unit_path), "%s", p);
            ok = true;
        }
    }
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    if (!ok) return false;

    if (load_out && load_sz > 0) {
        char *ls = NULL;
        if (sd_bus_get_property_string(bus, "org.freedesktop.systemd1", unit_path,
                                       "org.freedesktop.systemd1.Unit", "LoadState",
                                       &err, &ls) >= 0 && ls) {
            snprintf(load_out, load_sz, "%s", ls);
            free(ls);
        }
        sd_bus_error_free(&err);
    }
    if (active_out && active_sz > 0) {
        char *as = NULL;
        if (sd_bus_get_property_string(bus, "org.freedesktop.systemd1", unit_path,
                                       "org.freedesktop.systemd1.Unit", "ActiveState",
                                       &err, &as) >= 0 && as) {
            snprintf(active_out, active_sz, "%s", as);
            free(as);
        }
        sd_bus_error_free(&err);
    }
    return true;
}

/* Runtime-mask bluetooth.service so WirePlumber/PipeWire D-Bus probes to org.bluez
 * cannot reactivate bluetoothd while Android owns hci0 via HCI_CHANNEL_USER, then
 * stop bluetooth.service and wait synchronously until it is fully inactive. */
static void mask_and_stop_host_bluetoothd(void) {
    sd_bus *bus = NULL;
    if (sd_bus_open_system(&bus) < 0 || !bus) return;

    char load_st[32] = {0}, active_st[32] = {0};
    systemd_get_unit_state(bus, "bluetooth.service",
                           load_st, sizeof(load_st), active_st, sizeof(active_st));

    if (strcmp(load_st, "masked") != 0) {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_message *m = NULL, *reply = NULL;
        if (sd_bus_message_new_method_call(bus, &m,
                                           "org.freedesktop.systemd1",
                                           "/org/freedesktop/systemd1",
                                           "org.freedesktop.systemd1.Manager",
                                           "MaskUnitFiles") >= 0) {
            char *units[] = { "bluetooth.service", NULL };
            if (sd_bus_message_append_strv(m, units) >= 0 &&
                sd_bus_message_append(m, "bb", 1, 1) >= 0 &&
                sd_bus_call(bus, m, 0, &err, &reply) >= 0) {
                g_masked_bt_unit = true;
                sd_bus_message_unref(reply);
                reply = NULL;
                sd_bus_error_free(&err);
                (void)sd_bus_call_method(bus,
                                         "org.freedesktop.systemd1",
                                         "/org/freedesktop/systemd1",
                                         "org.freedesktop.systemd1.Manager",
                                         "Reload", &err, &reply, "");
                fprintf(stderr, "[robot-bt-hci] runtime-masked bluetooth.service to block D-Bus reactivation\n");
            }
        }
        sd_bus_message_unref(m);
        sd_bus_message_unref(reply);
        sd_bus_error_free(&err);
    }

    if (active_st[0] &&
        strcmp(active_st, "inactive") != 0 &&
        strcmp(active_st, "failed") != 0) {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_message *reply = NULL;
        int r = sd_bus_call_method(bus,
                                   "org.freedesktop.systemd1",
                                   "/org/freedesktop/systemd1",
                                   "org.freedesktop.systemd1.Manager",
                                   "StopUnit",
                                   &err, &reply, "ss",
                                   "bluetooth.service", "replace");
        sd_bus_message_unref(reply);
        sd_bus_error_free(&err);
        if (r >= 0) {
            fprintf(stderr, "[robot-bt-hci] stopping host bluetooth.service to yield hci\n");
            for (int step = 0; step < 60 && !g_stop; step++) {
                if (!systemd_get_unit_state(bus, "bluetooth.service",
                                            NULL, 0, active_st, sizeof(active_st)) ||
                    strcmp(active_st, "inactive") == 0 ||
                    strcmp(active_st, "failed") == 0) {
                    break;
                }
                usleep(50000);
            }
        }
    }

    sd_bus_flush_close_unref(bus);
}

static void unmask_host_bluetoothd(void) {
    if (!g_masked_bt_unit) return;
    sd_bus *bus = NULL;
    if (sd_bus_open_system(&bus) < 0 || !bus) return;

    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *m = NULL, *reply = NULL;
    if (sd_bus_message_new_method_call(bus, &m,
                                       "org.freedesktop.systemd1",
                                       "/org/freedesktop/systemd1",
                                       "org.freedesktop.systemd1.Manager",
                                       "UnmaskUnitFiles") >= 0) {
        char *units[] = { "bluetooth.service", NULL };
        if (sd_bus_message_append_strv(m, units) >= 0 &&
            sd_bus_message_append(m, "b", 1) >= 0 &&
            sd_bus_call(bus, m, 0, &err, &reply) >= 0) {
            sd_bus_message_unref(reply);
            reply = NULL;
            sd_bus_error_free(&err);
            (void)sd_bus_call_method(bus,
                                     "org.freedesktop.systemd1",
                                     "/org/freedesktop/systemd1",
                                     "org.freedesktop.systemd1.Manager",
                                     "Reload", &err, &reply, "");
            g_masked_bt_unit = false;
            fprintf(stderr, "[robot-bt-hci] unmasked runtime bluetooth.service override\n");
        }
    }
    sd_bus_message_unref(m);
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    sd_bus_flush_close_unref(bus);
}

static void unblock_bt_rfkill(void) {
    int fd = open("/dev/rfkill", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return;

    struct rfkill_event ev;
    while (read(fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
        if (ev.type == RFKILL_TYPE_BLUETOOTH && ev.soft != 0) {
            struct rfkill_event unblk;
            memset(&unblk, 0, sizeof(unblk));
            unblk.idx = ev.idx;
            unblk.type = RFKILL_TYPE_BLUETOOTH;
            unblk.op = RFKILL_OP_CHANGE;
            unblk.soft = 0;
            ssize_t w = write(fd, &unblk, sizeof(unblk));
            (void)w;
        }
    }
    close(fd);
}

static void drain_stale_hci_rx(int hci_fd) {
    uint8_t discard[HCI_MAX_PKT_SIZE];
    int drained = 0;
    for (int i = 0; i < 64; i++) {
        ssize_t n = recv(hci_fd, discard, sizeof(discard), MSG_DONTWAIT);
        if (n <= 0) break;
        drained++;
    }
    if (drained > 0) {
        fprintf(stderr, "[robot-bt-hci] drained %d stale HCI frame(s) after bind\n", drained);
    }
}

static int open_hci_user_channel(unsigned short hci_dev) {
    mask_and_stop_host_bluetoothd();
    unblock_bt_rfkill();

    int ctl = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
    if (ctl < 0) {
        fprintf(stderr, "[robot-bt-hci] socket(AF_BLUETOOTH) failed: %s\n", strerror(errno));
        return -1;
    }

    if (ioctl(ctl, HCIDEVDOWN, (unsigned long)hci_dev) < 0 && errno != EALREADY) {
        fprintf(stderr, "[robot-bt-hci] HCIDEVDOWN hci%u note: %s\n", hci_dev, strerror(errno));
    }

    int hci_fd = -1;
    for (int attempt = 0; attempt < 40 && !g_stop; attempt++) {
        int fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
        if (fd < 0) {
            fprintf(stderr, "[robot-bt-hci] user socket failed: %s\n", strerror(errno));
            break;
        }

        struct sockaddr_hci addr;
        memset(&addr, 0, sizeof(addr));
        addr.hci_family = AF_BLUETOOTH;
        addr.hci_dev = hci_dev;
        addr.hci_channel = HCI_CHANNEL_USER;

        if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            hci_fd = fd;
            break;
        }

        int saved = errno;
        close(fd);
        if (saved == EBUSY || saved == EUSERS || saved == EAGAIN) {
            (void)ioctl(ctl, HCIDEVDOWN, (unsigned long)hci_dev);
            usleep(50000);
            continue;
        }
        fprintf(stderr, "[robot-bt-hci] bind(HCI_CHANNEL_USER, hci%u) failed: %s\n",
                hci_dev, strerror(saved));
        break;
    }

    close(ctl);
    if (hci_fd >= 0) {
        drain_stale_hci_rx(hci_fd);
        fprintf(stderr, "[robot-bt-hci] bound hci%u exclusively via HCI_CHANNEL_USER\n", hci_dev);
    }
    return hci_fd;
}

static bool write_full_hci(int hci_fd, const uint8_t *buf, size_t len) {
    for (;;) {
        ssize_t w = write(hci_fd, buf, len);
        if (w == (ssize_t)len) return true;
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd p = { .fd = hci_fd, .events = POLLOUT, .revents = 0 };
            if (poll(&p, 1, 500) <= 0) return false;
            continue;
        }
        return false;
    }
}

static bool send_seqpkt(int cfd, const uint8_t *buf, size_t len) {
    for (;;) {
        ssize_t w = send(cfd, buf, len, MSG_NOSIGNAL);
        if (w == (ssize_t)len) return true;
        if (w < 0 && errno == EINTR) continue;
        return false;
    }
}

static int accept_authorized(int listen_fd) {
    int cfd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
    if (cfd < 0) return -1;

    struct ucred cred;
    socklen_t clen = sizeof(cred);
    memset(&cred, 0, sizeof(cred));
    if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) < 0 ||
        !peer_allowed(cred.uid)) {
        fprintf(stderr, "[robot-bt-hci] rejected uid=%u pid=%d\n",
                (unsigned)cred.uid, (int)cred.pid);
        close(cfd);
        return -1;
    }
    fprintf(stderr, "[robot-bt-hci] accepted uid=%u pid=%d\n",
            (unsigned)cred.uid, (int)cred.pid);
    return cfd;
}

static void ensure_parent_dir(const char *sock_path) {
    char dir[256];
    snprintf(dir, sizeof(dir), "%s", sock_path);
    char *slash = strrchr(dir, '/');
    if (slash && slash != dir) {
        *slash = '\0';
        mkdir(dir, 0755);
    }
}

static void usage(const char *argv0) {
    fprintf(stderr, "Usage: %s [--socket PATH] [--hci INDEX]\n", argv0);
}

int main(int argc, char **argv) {
    const char *sock_path = "/run/robot-bridge/bt-hci.sock";
    unsigned short hci_dev = 0;

    for (int i = 1; i < argc; i++) {
        if ((strcmp(argv[i], "--socket") == 0 || strcmp(argv[i], "-s") == 0) && i + 1 < argc) {
            sock_path = argv[++i];
        } else if ((strcmp(argv[i], "--hci") == 0 || strcmp(argv[i], "-i") == 0) && i + 1 < argc) {
            hci_dev = (unsigned short)atoi(argv[++i]);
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

    ensure_parent_dir(sock_path);
    unlink(sock_path);

    int listen_fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listen_fd < 0) {
        fprintf(stderr, "[robot-bt-hci] socket(AF_UNIX, SOCK_SEQPACKET) failed: %s\n", strerror(errno));
        return 1;
    }

    struct sockaddr_un un;
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    size_t sock_len = strlen(sock_path);
    if (sock_len >= sizeof(un.sun_path)) {
        fprintf(stderr, "[robot-bt-hci] socket path too long\n");
        close(listen_fd);
        return 1;
    }
    memcpy(un.sun_path, sock_path, sock_len + 1);

    if (bind(listen_fd, (struct sockaddr *)&un, sizeof(un)) < 0) {
        fprintf(stderr, "[robot-bt-hci] bind(%s) failed: %s\n", sock_path, strerror(errno));
        close(listen_fd);
        return 1;
    }
    chmod(sock_path, 0666);

    if (listen(listen_fd, 4) < 0) {
        fprintf(stderr, "[robot-bt-hci] listen(%s) failed: %s\n", sock_path, strerror(errno));
        close(listen_fd);
        unlink(sock_path);
        return 1;
    }

    struct stat sock_st;
    memset(&sock_st, 0, sizeof(sock_st));
    bool have_stat = (stat(sock_path, &sock_st) == 0);

    /* Mask & stop host bluetooth.service proactively before Waydroid boots so
     * WirePlumber cannot D-Bus-activate bluetoothd and race hci0 setup. */
    mask_and_stop_host_bluetoothd();

    fprintf(stderr, "[robot-bt-hci] listening on %s (SOCK_SEQPACKET -> hci%u)\n", sock_path, hci_dev);
    sd_notify(0, "READY=1");

    int client_fd = -1;
    int hci_fd = -1;
    bool client_sent_cmd = false;
    uint8_t pkt[HCI_MAX_PKT_SIZE];

    while (!g_stop) {
        struct pollfd pfds[3];
        nfds_t nfds = 0;

        pfds[nfds].fd = listen_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;

        int idx_client = -1;
        int idx_hci = -1;
        if (client_fd >= 0 && hci_fd >= 0) {
            idx_client = (int)nfds;
            pfds[nfds].fd = client_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;

            idx_hci = (int)nfds;
            pfds[nfds].fd = hci_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }

        int pr = poll(pfds, nfds, 500);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;

        /* New incoming client connection */
        if (pfds[0].revents & POLLIN) {
            int new_cfd = accept_authorized(listen_fd);
            if (new_cfd >= 0) {
                /* Release previous session cleanly if HAL restarted */
                if (hci_fd >= 0) { close(hci_fd); hci_fd = -1; }
                if (client_fd >= 0) { close(client_fd); client_fd = -1; }
                client_sent_cmd = false;

                int new_hci = open_hci_user_channel(hci_dev);
                if (new_hci < 0) {
                    fprintf(stderr, "[robot-bt-hci] failed to claim hci%u; closing client\n", hci_dev);
                    close(new_cfd);
                } else {
                    client_fd = new_cfd;
                    hci_fd = new_hci;
                    client_sent_cmd = false;
                }
            }
            continue;
        }

        /* Android HAL -> hci0 */
        if (idx_client >= 0 && (pfds[idx_client].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n = recv(client_fd, pkt, sizeof(pkt), 0);
            if (n <= 0) {
                fprintf(stderr, "[robot-bt-hci] client disconnected; releasing hci%u\n", hci_dev);
                close(hci_fd); hci_fd = -1;
                close(client_fd); client_fd = -1;
                client_sent_cmd = false;
                continue;
            }
            if (pkt[0] >= 0x01 && pkt[0] <= 0x05) {
                if (pkt[0] == 0x01) client_sent_cmd = true;
                if (!write_full_hci(hci_fd, pkt, (size_t)n)) {
                    fprintf(stderr, "[robot-bt-hci] write to hci%u failed: %s\n", hci_dev, strerror(errno));
                    close(hci_fd); hci_fd = -1;
                    close(client_fd); client_fd = -1;
                    client_sent_cmd = false;
                    continue;
                }
            }
        }

        /* hci0 -> Android HAL */
        if (idx_hci >= 0 && hci_fd >= 0 && (pfds[idx_hci].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n = read(hci_fd, pkt, sizeof(pkt));
            if (n <= 0) {
                if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
                fprintf(stderr, "[robot-bt-hci] hci%u read closed/error: %s\n", hci_dev, strerror(errno));
                close(hci_fd); hci_fd = -1;
                close(client_fd); client_fd = -1;
                client_sent_cmd = false;
                continue;
            }
            /* Only relay valid host-bound H4 packet types (ACL=2, SCO=3, EVT=4, ISO=5);
             * drop kernel-internal HCI_VENDOR_PKT(0xff)/HCI_DRV_PKT(0xfe). */
            if (n < 2 || pkt[0] < 0x02 || pkt[0] > 0x05) {
                continue;
            }
            /* Never forward unsolicited/stale HCI events before Android sends its first HCI command */
            if (!client_sent_cmd && pkt[0] == 0x04) {
                fprintf(stderr, "[robot-bt-hci] dropped pre-command HCI event 0x%02x (len=%zd)\n",
                        pkt[1], n);
                continue;
            }
            if (!send_seqpkt(client_fd, pkt, (size_t)n)) {
                fprintf(stderr, "[robot-bt-hci] send to client failed; releasing hci%u\n", hci_dev);
                close(hci_fd); hci_fd = -1;
                close(client_fd); client_fd = -1;
                client_sent_cmd = false;
                continue;
            }
        }
    }

    sd_notify(0, "STOPPING=1");
    if (hci_fd >= 0) close(hci_fd);
    if (client_fd >= 0) close(client_fd);
    close(listen_fd);
    unmask_host_bluetoothd();

    if (have_stat) {
        struct stat cur;
        if (stat(sock_path, &cur) == 0 &&
            cur.st_ino == sock_st.st_ino && cur.st_dev == sock_st.st_dev) {
            unlink(sock_path);
        }
    }
    return 0;
}
