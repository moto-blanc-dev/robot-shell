#include "bridge.h"
#include "bridge_dsds.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <systemd/sd-daemon.h>
#include <unistd.h>

static bridge_ctx_t *g_ctx = NULL;

static void on_term_signal(int sig) {
    (void)sig;
    if (g_ctx) {
        g_ctx->stop_requested = true;
    }
}

static void print_usage(const char *argv0) {
    fprintf(stderr,
            "Usage: %s [--socket-dir DIR] [--wm-socket PATH] [--polkit-session-relay]\n"
            "  --socket-dir DIR         Directory for {auth,sys,hal,camera}.sock (default: /run/robot-bridge)\n"
            "  --wm-socket PATH         Path to robot-wm control socket (default: $XDG_RUNTIME_DIR/robot-wm.sock)\n"
            "  --polkit-session-relay   Run lightweight session-scoped Polkit agent relay into auth.sock\n",
            argv0);
}

int main(int argc, char **argv) {
    const char *env_dir = getenv("ROBOT_BRIDGE_DIR");
    const char *env_wm = getenv("ROBOT_WM_SOCKET");

    /* Ensure XDG_RUNTIME_DIR is populated so PipeWire, wpctl, and user D-Bus work reliably */
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    if (!xdg || !xdg[0]) {
        char buf[64];
        snprintf(buf, sizeof(buf), "/run/user/%u", (unsigned)getuid());
        setenv("XDG_RUNTIME_DIR", buf, 0);
        xdg = getenv("XDG_RUNTIME_DIR");
    }

    bridge_ctx_t *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) return 1;

    snprintf(ctx->socket_dir, sizeof(ctx->socket_dir), "%s",
             (env_dir && env_dir[0]) ? env_dir : "/run/robot-bridge");
    if (env_wm && env_wm[0]) {
        snprintf(ctx->wm_socket_path, sizeof(ctx->wm_socket_path), "%s", env_wm);
    } else {
        snprintf(ctx->wm_socket_path, sizeof(ctx->wm_socket_path), "%s/robot-wm.sock",
                 (xdg && xdg[0]) ? xdg : "/run/user/1000");
    }

    bool polkit_relay = false;
    for (int i = 1; i < argc; i++) {
        if ((strcmp(argv[i], "--socket-dir") == 0 || strcmp(argv[i], "-d") == 0) && i + 1 < argc) {
            snprintf(ctx->socket_dir, sizeof(ctx->socket_dir), "%s", argv[++i]);
        } else if ((strcmp(argv[i], "--wm-socket") == 0 || strcmp(argv[i], "-w") == 0) && i + 1 < argc) {
            snprintf(ctx->wm_socket_path, sizeof(ctx->wm_socket_path), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--polkit-session-relay") == 0) {
            polkit_relay = true;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            free(ctx);
            return 0;
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            print_usage(argv[0]);
            free(ctx);
            return 2;
        }
    }

    if (polkit_relay) {
        char sock_dir[256];
        snprintf(sock_dir, sizeof(sock_dir), "%s", ctx->socket_dir);
        free(ctx);
        return bridge_polkit_run_session_relay(sock_dir);
    }

    pthread_mutex_init(&ctx->clients_lock, NULL);
    pthread_mutex_init(&ctx->sys_bus_lock, NULL);
    pthread_mutex_init(&ctx->user_bus_lock, NULL);
    pthread_mutex_init(&ctx->ev_cmd_lock, NULL);
    pthread_mutex_init(&ctx->wm_write_lock, NULL);
    pthread_mutex_init(&ctx->fold_lock, NULL);
    pthread_mutex_init(&ctx->sensor_lock, NULL);
    pthread_cond_init(&ctx->sensor_cv, NULL);
    pthread_mutex_init(&ctx->audio_lock, NULL);
    pthread_mutex_init(&ctx->pam_lock, NULL);
    pthread_mutex_init(&ctx->modem_id_lock, NULL);
    pthread_mutex_init(&ctx->gnss_ctrl_lock, NULL);
    pthread_mutex_init(&ctx->gnss_lock, NULL);
    {
        pthread_condattr_t cattr;
        if (pthread_condattr_init(&cattr) == 0) {
            if (pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC) == 0 &&
                pthread_cond_init(&ctx->gnss_cv, &cattr) == 0) {
                ctx->gnss_cv_monotonic = true;
            } else {
                pthread_cond_init(&ctx->gnss_cv, NULL);
                ctx->gnss_cv_monotonic = false;
            }
            pthread_condattr_destroy(&cattr);
        } else {
            pthread_cond_init(&ctx->gnss_cv, NULL);
            ctx->gnss_cv_monotonic = false;
        }
    }
    pthread_mutex_init(&ctx->gnss_qrtr_io_lock, NULL);
    ctx->gnss_qrtr_fd = -1;
    pthread_mutex_init(&ctx->haptics_lock, NULL);
    ctx->haptics_ff_fd = -1;
    ctx->haptics_ff_effect_id = -1;
    ctx->gnss_interval_ms = 1000;
    for (int i = 0; i < BRIDGE_AUDIO_COUNT; i++) {
        ctx->stream_volumes[i] = -1;
        ctx->stream_muted[i] = false;
    }

    g_ctx = ctx;
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_term_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    bridge_camera_init(ctx);
    bridge_pkg_init(ctx);
    bridge_dbus_start(ctx);
    bridge_dsds_init(ctx);
    bridge_polkit_init(ctx);
    bridge_hal_start_sensors(ctx);

    int rc = bridge_run_server(ctx);
    sd_notify(0, "STOPPING=1");

    ctx->stop_requested = true;
    bridge_hal_stop_sensors(ctx);
    bridge_polkit_shutdown(ctx);
    bridge_dsds_shutdown(ctx);
    bridge_hal_shutdown(ctx);
    bridge_pkg_shutdown(ctx);
    bridge_camera_shutdown(ctx);
    bridge_dbus_stop(ctx);

    pthread_mutex_destroy(&ctx->haptics_lock);
    pthread_mutex_destroy(&ctx->gnss_qrtr_io_lock);
    pthread_cond_destroy(&ctx->gnss_cv);
    pthread_mutex_destroy(&ctx->gnss_lock);
    pthread_mutex_destroy(&ctx->gnss_ctrl_lock);
    pthread_mutex_destroy(&ctx->modem_id_lock);
    pthread_mutex_destroy(&ctx->pam_lock);
    pthread_mutex_destroy(&ctx->audio_lock);
    pthread_cond_destroy(&ctx->sensor_cv);
    pthread_mutex_destroy(&ctx->sensor_lock);
    pthread_mutex_destroy(&ctx->fold_lock);
    pthread_mutex_destroy(&ctx->wm_write_lock);
    pthread_mutex_destroy(&ctx->ev_cmd_lock);
    pthread_mutex_destroy(&ctx->user_bus_lock);
    pthread_mutex_destroy(&ctx->sys_bus_lock);
    pthread_mutex_destroy(&ctx->clients_lock);
    g_ctx = NULL;
    free(ctx);
    return rc;
}
