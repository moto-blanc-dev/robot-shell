#include "bridge.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <systemd/sd-daemon.h>
#include <unistd.h>

static const struct {
    const char *filename;
    mode_t mode;
    bool privileged_only;
} kSockSpecs[BRIDGE_SOCK_COUNT] = {
    [BRIDGE_SOCK_AUTH]   = { "auth.sock",   0660, true  },
    [BRIDGE_SOCK_SYS]    = { "sys.sock",    0660, true  },
    [BRIDGE_SOCK_HAL]    = { "hal.sock",    0666, false },
    [BRIDGE_SOCK_CAMERA] = { "camera.sock", 0666, false },
};

/* =========================================================================
 * Thread-safe NDJSON Send (with optional SCM_RIGHTS fd)
 * ========================================================================= */
static bool send_line_internal(bridge_client_t *c, const char *json_line, int fd_to_send) {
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
    } else if (fd_to_send >= 0) {
        struct iovec iov = { .iov_base = buf, .iov_len = total };
        union {
            char buf[CMSG_SPACE(sizeof(int))];
            struct cmsghdr align;
        } u;
        memset(&u, 0, sizeof(u));
        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = u.buf;
        msg.msg_controllen = sizeof(u.buf);
        struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cmsg), &fd_to_send, sizeof(int));

        ssize_t n;
        do {
            n = sendmsg(c->fd, &msg, MSG_NOSIGNAL);
        } while (n < 0 && errno == EINTR);
        if (n <= 0) {
            ok = false;
        } else if ((size_t)n < total) {
            size_t off = (size_t)n;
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

bool bridge_client_send_line(bridge_client_t *c, const char *json_line) {
    return send_line_internal(c, json_line, -1);
}

bool bridge_client_send_line_fd(bridge_client_t *c, const char *json_line, int fd_to_send) {
    return send_line_internal(c, json_line, fd_to_send);
}

bool bridge_client_send_ok(bridge_client_t *c, int64_t id, const char *extra_fields_json) {
    sbuf_t sb;
    sbuf_init(&sb, (extra_fields_json ? strlen(extra_fields_json) : 0) + 64);
    if (extra_fields_json && extra_fields_json[0]) {
        sbuf_printf(&sb, "{\"id\":%lld,\"ok\":true,%s}", (long long)id, extra_fields_json);
    } else {
        sbuf_printf(&sb, "{\"id\":%lld,\"ok\":true}", (long long)id);
    }
    bool ok = bridge_client_send_line(c, sb.data);
    sbuf_free(&sb);
    return ok;
}

bool bridge_client_send_err(bridge_client_t *c, int64_t id, const char *error_msg) {
    sbuf_t sb;
    sbuf_init(&sb, 128);
    sbuf_printf(&sb, "{\"id\":%lld,\"ok\":false,\"error\":", (long long)id);
    sbuf_append_json_str(&sb, error_msg ? error_msg : "error");
    sbuf_append_char(&sb, '}');
    bool ok = bridge_client_send_line(c, sb.data);
    sbuf_free(&sb);
    return ok;
}

void bridge_send_to_client_id(bridge_ctx_t *ctx, uint64_t client_id, const char *json_line) {
    if (!ctx || client_id == 0 || !json_line) return;
    pthread_mutex_lock(&ctx->clients_lock);
    for (int i = 0; i < BRIDGE_MAX_CLIENTS; i++) {
        bridge_client_t *cl = ctx->clients[i];
        if (cl && cl->active && !cl->closed && cl->client_id == client_id) {
            bridge_client_send_line(cl, json_line);
            break;
        }
    }
    pthread_mutex_unlock(&ctx->clients_lock);
}

void bridge_broadcast(bridge_ctx_t *ctx, bridge_sock_kind_t kind, uint32_t topic_bit, const char *json_line) {
    if (!ctx || !json_line) return;
    pthread_mutex_lock(&ctx->clients_lock);
    for (int i = 0; i < BRIDGE_MAX_CLIENTS; i++) {
        bridge_client_t *cl = ctx->clients[i];
        if (cl && cl->active && !cl->closed && cl->kind == kind && (cl->topics & topic_bit)) {
            bridge_client_send_line(cl, json_line);
        }
    }
    pthread_mutex_unlock(&ctx->clients_lock);
}

/* =========================================================================
 * Per-Client Reader & Command Dispatch Thread
 * ========================================================================= */
static void dispatch_line(bridge_client_t *c, char *line) {
    const char *p = json_skip_ws(line);
    if (!*p) return;
    if (*p != '{') {
        bridge_client_send_err(c, 0, "expected json object");
        return;
    }

    int64_t id = 0;
    json_get_int64(p, "id", &id);
    char cmd[64] = {0};
    if (!json_get_string(p, "cmd", cmd, sizeof(cmd)) || !cmd[0]) {
        bridge_client_send_err(c, id, "missing cmd");
        return;
    }

    switch (c->kind) {
    case BRIDGE_SOCK_AUTH:
        bridge_auth_handle(c->ctx, c, id, cmd, p);
        break;
    case BRIDGE_SOCK_SYS:
        bridge_sys_handle(c->ctx, c, id, cmd, p);
        break;
    case BRIDGE_SOCK_HAL:
        bridge_hal_handle(c->ctx, c, id, cmd, p);
        break;
    case BRIDGE_SOCK_CAMERA:
        bridge_camera_handle(c->ctx, c, id, cmd, p);
        break;
    default:
        bridge_client_send_err(c, id, "invalid socket");
        break;
    }
}

static void *client_thread_main(void *arg) {
    bridge_client_t *c = arg;
    bridge_ctx_t *ctx = c->ctx;
    char *buf = malloc(BRIDGE_MAX_LINE);
    if (!buf) goto cleanup;

    size_t len = 0;
    while (!ctx->stop_requested && !c->closed) {
        struct pollfd pfd = { .fd = c->fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, 250);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
        if (!(pfd.revents & POLLIN)) continue;

        if (len + 1 >= BRIDGE_MAX_LINE) {
            bridge_client_send_err(c, 0, "line too long");
            break;
        }
        ssize_t n = recv(c->fd, buf + len, BRIDGE_MAX_LINE - 1 - len, 0);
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
            dispatch_line(c, start);
            if (c->kind == BRIDGE_SOCK_AUTH) {
                explicit_bzero(start, (size_t)(nl - start));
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

    if (c->kind == BRIDGE_SOCK_AUTH) {
        explicit_bzero(buf, BRIDGE_MAX_LINE);
    }
    free(buf);

cleanup:
    if (c->kind == BRIDGE_SOCK_AUTH) {
        bridge_auth_on_client_disconnect(ctx, c->client_id);
    } else if (c->kind == BRIDGE_SOCK_SYS) {
        bridge_sys_on_client_disconnect(ctx, c->client_id);
    } else if (c->kind == BRIDGE_SOCK_CAMERA) {
        bridge_camera_on_client_disconnect(ctx, c->client_id);
    } else if (c->kind == BRIDGE_SOCK_HAL) {
        bridge_hal_on_client_disconnect(ctx, c);
    }

    pthread_mutex_lock(&ctx->clients_lock);
    pthread_mutex_lock(&c->write_lock);
    c->closed = true;
    c->active = false;
    if (c->fd >= 0) {
        close(c->fd);
        c->fd = -1;
    }
    pthread_mutex_unlock(&c->write_lock);
    for (int i = 0; i < BRIDGE_MAX_CLIENTS; i++) {
        if (ctx->clients[i] == c) {
            ctx->clients[i] = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&ctx->clients_lock);

    pthread_mutex_destroy(&c->write_lock);
    free(c);
    return NULL;
}

/* =========================================================================
 * Socket Creation, SO_PEERCRED Enforcement & Accept Loop
 * ========================================================================= */
static bool peer_uid_allowed(bridge_sock_kind_t kind, uid_t uid) {
    if (kSockSpecs[kind].privileged_only) {
        return (uid == 0 || uid == 1000 || uid == getuid());
    }
    /* HAL & camera sockets: allow all Android system/HAL UIDs (< 10000), block untrusted apps */
    return (uid < 10000);
}

static bool bind_one_socket(bridge_ctx_t *ctx, bridge_sock_kind_t kind) {
    snprintf(ctx->sock_paths[kind], sizeof(ctx->sock_paths[kind]),
             "%s/%s", ctx->socket_dir, kSockSpecs[kind].filename);

    unlink(ctx->sock_paths[kind]);

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        fprintf(stderr, "[robot-linux-bridge] socket(%s) failed: %s\n",
                ctx->sock_paths[kind], strerror(errno));
        return false;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    size_t path_len = strlen(ctx->sock_paths[kind]);
    if (path_len >= sizeof(addr.sun_path)) {
        fprintf(stderr, "[robot-linux-bridge] socket path too long: %s\n", ctx->sock_paths[kind]);
        close(fd);
        return false;
    }
    memcpy(addr.sun_path, ctx->sock_paths[kind], path_len + 1);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "[robot-linux-bridge] bind(%s) failed: %s\n",
                ctx->sock_paths[kind], strerror(errno));
        close(fd);
        return false;
    }
    chmod(ctx->sock_paths[kind], kSockSpecs[kind].mode);

    if (listen(fd, 16) < 0) {
        fprintf(stderr, "[robot-linux-bridge] listen(%s) failed: %s\n",
                ctx->sock_paths[kind], strerror(errno));
        close(fd);
        unlink(ctx->sock_paths[kind]);
        return false;
    }

    struct stat st;
    if (stat(ctx->sock_paths[kind], &st) == 0) {
        ctx->sock_inodes[kind] = st.st_ino;
        ctx->sock_devs[kind] = st.st_dev;
    }
    ctx->listen_fds[kind] = fd;
    return true;
}

static void cleanup_sockets(bridge_ctx_t *ctx) {
    for (int i = 0; i < BRIDGE_SOCK_COUNT; i++) {
        if (ctx->listen_fds[i] >= 0) {
            close(ctx->listen_fds[i]);
            ctx->listen_fds[i] = -1;
        }
        if (ctx->sock_paths[i][0]) {
            struct stat st;
            if (stat(ctx->sock_paths[i], &st) == 0 &&
                st.st_ino == ctx->sock_inodes[i] &&
                st.st_dev == ctx->sock_devs[i]) {
                unlink(ctx->sock_paths[i]);
            }
        }
    }
}

static void accept_client(bridge_ctx_t *ctx, bridge_sock_kind_t kind) {
    int cfd = accept4(ctx->listen_fds[kind], NULL, NULL, SOCK_CLOEXEC);
    if (cfd < 0) return;

    struct ucred cred;
    socklen_t clen = sizeof(cred);
    memset(&cred, 0, sizeof(cred));
    if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) < 0 ||
        !peer_uid_allowed(kind, cred.uid)) {
        fprintf(stderr, "[robot-linux-bridge] rejected uid=%u pid=%d on %s\n",
                (unsigned)cred.uid, (int)cred.pid, kSockSpecs[kind].filename);
        close(cfd);
        return;
    }

    struct timeval snd_tv = { .tv_sec = 2, .tv_usec = 0 };
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &snd_tv, sizeof(snd_tv));

    bridge_client_t *cl = calloc(1, sizeof(*cl));
    if (!cl) {
        close(cfd);
        return;
    }
    cl->ctx = ctx;
    cl->fd = cfd;
    cl->kind = kind;
    cl->peer_uid = cred.uid;
    cl->peer_pid = cred.pid;
    cl->sensor_period_ms = 100;
    cl->active = true;
    pthread_mutex_init(&cl->write_lock, NULL);

    pthread_mutex_lock(&ctx->clients_lock);
    int slot = -1;
    for (int i = 0; i < BRIDGE_MAX_CLIENTS; i++) {
        if (!ctx->clients[i]) { slot = i; break; }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&ctx->clients_lock);
        pthread_mutex_destroy(&cl->write_lock);
        free(cl);
        close(cfd);
        return;
    }
    cl->client_id = ++ctx->next_client_id;
    ctx->clients[slot] = cl;
    pthread_mutex_unlock(&ctx->clients_lock);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&cl->thread, &attr, client_thread_main, cl) != 0) {
        pthread_attr_destroy(&attr);
        pthread_mutex_lock(&ctx->clients_lock);
        ctx->clients[slot] = NULL;
        pthread_mutex_unlock(&ctx->clients_lock);
        pthread_mutex_destroy(&cl->write_lock);
        free(cl);
        close(cfd);
        return;
    }
    pthread_attr_destroy(&attr);
}

int bridge_run_server(bridge_ctx_t *ctx) {
    mkdir(ctx->socket_dir, 0755);
    chmod(ctx->socket_dir, 0755);

    for (int i = 0; i < BRIDGE_SOCK_COUNT; i++) {
        ctx->listen_fds[i] = -1;
    }
    for (int i = 0; i < BRIDGE_SOCK_COUNT; i++) {
        if (!bind_one_socket(ctx, (bridge_sock_kind_t)i)) {
            cleanup_sockets(ctx);
            return 1;
        }
    }

    fprintf(stderr, "[robot-linux-bridge] v" BRIDGE_VERSION " listening on %s/{auth,sys,hal,camera}.sock\n",
            ctx->socket_dir);
    sd_notify(0, "READY=1");

    while (!ctx->stop_requested) {
        struct pollfd pfds[BRIDGE_SOCK_COUNT];
        for (int i = 0; i < BRIDGE_SOCK_COUNT; i++) {
            pfds[i].fd = ctx->listen_fds[i];
            pfds[i].events = POLLIN;
            pfds[i].revents = 0;
        }
        int pr = poll(pfds, BRIDGE_SOCK_COUNT, 250);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;
        for (int i = 0; i < BRIDGE_SOCK_COUNT; i++) {
            if (pfds[i].revents & POLLIN) {
                accept_client(ctx, (bridge_sock_kind_t)i);
            }
        }
    }

    /* Close all active client sockets so detached threads exit cleanly */
    pthread_mutex_lock(&ctx->clients_lock);
    for (int i = 0; i < BRIDGE_MAX_CLIENTS; i++) {
        bridge_client_t *cl = ctx->clients[i];
        if (cl && cl->fd >= 0) {
            cl->closed = true;
            shutdown(cl->fd, SHUT_RDWR);
        }
    }
    pthread_mutex_unlock(&ctx->clients_lock);

    /* Wait briefly for detached client threads to drain */
    for (int step = 0; step < 20; step++) {
        bool any = false;
        pthread_mutex_lock(&ctx->clients_lock);
        for (int i = 0; i < BRIDGE_MAX_CLIENTS; i++) {
            if (ctx->clients[i]) { any = true; break; }
        }
        pthread_mutex_unlock(&ctx->clients_lock);
        if (!any) break;
        usleep(50000);
    }

    cleanup_sockets(ctx);
    return 0;
}
