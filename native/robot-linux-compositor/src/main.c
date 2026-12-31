#include "lwc.h"

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

uint64_t lwc_now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

struct scale_notify_ctx {
	struct lwc_server *server;
	double scale;
	int32_t int_scale;
};

static void notify_surface_scale_iter(struct wlr_surface *surface, int sx, int sy, void *data) {
	struct scale_notify_ctx *ctx = data;
	(void)sx;
	(void)sy;
	if (!surface) {
		return;
	}
	if (ctx->server->headless_output) {
		wlr_surface_send_enter(surface, ctx->server->headless_output);
	}
	wlr_fractional_scale_v1_notify_scale(surface, ctx->scale);
	wlr_surface_set_preferred_buffer_scale(surface, ctx->int_scale);
}

void lwc_surface_notify_output_scale(struct lwc_server *server,
		struct wlr_surface *root, double scale) {
	if (!server || !root) {
		return;
	}
	if (scale < 0.5) {
		scale = LINUX_WM_DEFAULT_SCALE;
	}
	int32_t int_scale = (int32_t)ceil(scale);
	if (int_scale < 1) {
		int_scale = 1;
	}
	struct scale_notify_ctx ctx = {
		.server = server,
		.scale = scale,
		.int_scale = int_scale,
	};
	wlr_surface_for_each_surface(root, notify_surface_scale_iter, &ctx);
	/* Ensure root itself gets notified even before mapped */
	notify_surface_scale_iter(root, 0, 0, &ctx);
}

static int handle_term_signal(int sig, void *data) {
	struct lwc_server *server = data;
	wlr_log(WLR_INFO, "Received signal %d, shutting down robot-linux-compositor", sig);
	wl_display_terminate(server->wl_display);
	return 0;
}

static bool write_env_file(const struct lwc_server *server) {
	if (!server->env_file_path[0]) {
		return true;
	}
	char tmp_path[300];
	snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d",
		server->env_file_path, (int)getpid());

	int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0) {
		wlr_log(WLR_ERROR, "Failed to create env file '%s': %s",
			tmp_path, strerror(errno));
		return false;
	}

	const char *x11_disp = lwc_xwayland_display_name(server);
	char buf[1024];
	int n;
	if (x11_disp && x11_disp[0]) {
		n = snprintf(buf, sizeof(buf),
			"WAYLAND_DISPLAY=%s\n"
			"DISPLAY=%s\n"
			"ROBOT_LINUX_WM_SOCKET=%s\n",
			server->wayland_display_name ? server->wayland_display_name : "",
			x11_disp,
			server->socket_path);
	} else {
		n = snprintf(buf, sizeof(buf),
			"WAYLAND_DISPLAY=%s\n"
			"ROBOT_LINUX_WM_SOCKET=%s\n",
			server->wayland_display_name ? server->wayland_display_name : "",
			server->socket_path);
	}

	bool ok = false;
	if (n > 0 && (size_t)n < sizeof(buf)) {
		ssize_t wr = write(fd, buf, (size_t)n);
		ok = (wr == n);
	}
	if (close(fd) != 0) {
		ok = false;
	}
	if (!ok) {
		unlink(tmp_path);
		wlr_log(WLR_ERROR, "Failed to write env file '%s'", tmp_path);
		return false;
	}
	if (chmod(tmp_path, 0644) != 0) {
		wlr_log(WLR_DEBUG, "chmod(%s, 0644) failed: %s", tmp_path, strerror(errno));
	}
	if (rename(tmp_path, server->env_file_path) != 0) {
		wlr_log(WLR_ERROR, "rename('%s' -> '%s') failed: %s",
			tmp_path, server->env_file_path, strerror(errno));
		unlink(tmp_path);
		return false;
	}
	wlr_log(WLR_INFO, "Wrote environment file: %s", server->env_file_path);
	return true;
}

static void remove_env_file(const struct lwc_server *server) {
	if (server->env_file_path[0]) {
		unlink(server->env_file_path);
	}
}

static void usage(const char *prog) {
	fprintf(stderr,
		"Usage: %s [options]\n"
		"  -s, --socket <path>           IPC socket path (default: %s)\n"
		"  -w, --wayland-display <name>  Wayland socket name (default: %s)\n"
		"  -e, --env-file <path>         Environment file path (default: $XDG_RUNTIME_DIR/%s)\n"
		"  -r, --render-node <path>      DRM render node override (default: auto / %s)\n"
		"      --no-xwayland             Disable lazy XWayland support\n"
		"  -d, --debug                   Enable verbose WLR_DEBUG logging\n"
		"  -h, --help                    Show this help message\n",
		prog,
		LINUX_WM_DEFAULT_SOCKET_PATH,
		LINUX_WM_DEFAULT_WAYLAND_NAME,
		LINUX_WM_ENV_FILE_BASENAME,
		LINUX_WM_DEFAULT_RENDER_NODE);
}

int main(int argc, char *argv[]) {
	enum wlr_log_importance log_level = WLR_INFO;
	const char *socket_opt = getenv("ROBOT_LINUX_WM_SOCKET");
	const char *wayland_opt = getenv("ROBOT_LINUX_WAYLAND_DISPLAY");
	const char *env_file_opt = getenv("ROBOT_LINUX_ENV_FILE");
	const char *render_node_opt = getenv("WLR_RENDER_DRM_DEVICE");
	bool enable_xwayland = true;

	static const struct option long_opts[] = {
		{"socket", required_argument, NULL, 's'},
		{"wayland-display", required_argument, NULL, 'w'},
		{"env-file", required_argument, NULL, 'e'},
		{"render-node", required_argument, NULL, 'r'},
		{"no-xwayland", no_argument, NULL, 1001},
		{"debug", no_argument, NULL, 'd'},
		{"help", no_argument, NULL, 'h'},
		{NULL, 0, NULL, 0},
	};

	int opt;
	while ((opt = getopt_long(argc, argv, "s:w:e:r:dh", long_opts, NULL)) != -1) {
		switch (opt) {
		case 's':
			socket_opt = optarg;
			break;
		case 'w':
			wayland_opt = optarg;
			break;
		case 'e':
			env_file_opt = optarg;
			break;
		case 'r':
			render_node_opt = optarg;
			break;
		case 1001:
			enable_xwayland = false;
			break;
		case 'd':
			log_level = WLR_DEBUG;
			break;
		case 'h':
		default:
			usage(argv[0]);
			return opt == 'h' ? 0 : 1;
		}
	}

	wlr_log_init(log_level, NULL);
	signal(SIGPIPE, SIG_IGN);

	int ret = 1;
	struct lwc_server server = {0};
	server.next_win_id = 1;
	server.next_popup_id = 1;
	server.drm_fd = -1;
	server.ipc_listen_fd = -1;
	server.last_scale = LINUX_WM_DEFAULT_SCALE;
	server.enable_xwayland = enable_xwayland;
	wl_list_init(&server.windows);
	wl_list_init(&server.popups);
	wl_list_init(&server.text_inputs);
	wl_list_init(&server.text_inputs_v1);

	const char *runtime_dir = getenv("XDG_RUNTIME_DIR");
	if (!runtime_dir || !runtime_dir[0]) {
		runtime_dir = "/tmp";
	}

	snprintf(server.socket_path, sizeof(server.socket_path), "%s",
		(socket_opt && socket_opt[0]) ? socket_opt : LINUX_WM_DEFAULT_SOCKET_PATH);
	snprintf(server.wayland_display_req, sizeof(server.wayland_display_req), "%s",
		(wayland_opt && wayland_opt[0]) ? wayland_opt : LINUX_WM_DEFAULT_WAYLAND_NAME);
	if (env_file_opt && env_file_opt[0]) {
		snprintf(server.env_file_path, sizeof(server.env_file_path), "%s", env_file_opt);
	} else {
		snprintf(server.env_file_path, sizeof(server.env_file_path), "%s/%s",
			runtime_dir, LINUX_WM_ENV_FILE_BASENAME);
	}

	/* Prefer explicit DRM render node (/dev/dri/renderD128 on blanc) for zero-copy GPU rendering */
	if (render_node_opt && render_node_opt[0]) {
		snprintf(server.render_node_path, sizeof(server.render_node_path), "%s", render_node_opt);
		setenv("WLR_RENDER_DRM_DEVICE", server.render_node_path, 1);
	} else if (access(LINUX_WM_DEFAULT_RENDER_NODE, R_OK | W_OK) == 0) {
		snprintf(server.render_node_path, sizeof(server.render_node_path), "%s",
			LINUX_WM_DEFAULT_RENDER_NODE);
		setenv("WLR_RENDER_DRM_DEVICE", server.render_node_path, 0);
	}

	server.wl_display = wl_display_create();
	if (!server.wl_display) {
		wlr_log(WLR_ERROR, "Failed to create wl_display");
		return 1;
	}
	server.event_loop = wl_display_get_event_loop(server.wl_display);

	server.backend = wlr_headless_backend_create(server.event_loop);
	if (!server.backend) {
		wlr_log(WLR_ERROR, "Failed to create wlr_headless_backend");
		goto err_display;
	}

	server.renderer = wlr_renderer_autocreate(server.backend);
	if (!server.renderer) {
		wlr_log(WLR_ERROR, "Failed to create wlr_renderer");
		goto err_backend;
	}

	if (!wlr_renderer_init_wl_shm(server.renderer, server.wl_display)) {
		wlr_log(WLR_ERROR, "Failed to initialize wl_shm");
		goto err_renderer;
	}

	server.allocator = wlr_allocator_autocreate(server.backend, server.renderer);
	if (!server.allocator) {
		wlr_log(WLR_ERROR, "Failed to create wlr_allocator");
		goto err_renderer;
	}

	server.compositor = wlr_compositor_create(server.wl_display, 6, server.renderer);
	server.subcompositor = wlr_subcompositor_create(server.wl_display);
	server.data_device_mgr = wlr_data_device_manager_create(server.wl_display);
	wlr_viewporter_create(server.wl_display);
	wlr_single_pixel_buffer_manager_v1_create(server.wl_display);
	wlr_fractional_scale_manager_v1_create(server.wl_display, 1);
	server.alpha_modifier = wlr_alpha_modifier_v1_create(server.wl_display);
	server.presentation = wlr_presentation_create(server.wl_display, server.backend, 2);

	/*
	 * Scene graph holds per-window and per-popup scene trees without attaching a
	 * wlr_scene_output so per-window scale / fractional_scale_v1 is never overwritten.
	 */
	server.scene = wlr_scene_create();
	server.windows_tree = wlr_scene_tree_create(&server.scene->tree);
	server.detached_popups_tree = wlr_scene_tree_create(&server.scene->tree);

	server.output_layout = wlr_output_layout_create(server.wl_display);
	server.xdg_output_mgr = wlr_xdg_output_manager_v1_create(
		server.wl_display, server.output_layout);

	if (wlr_renderer_get_texture_formats(server.renderer, WLR_BUFFER_CAP_DMABUF) != NULL) {
		server.linux_dmabuf = wlr_linux_dmabuf_v1_create_with_renderer(
			server.wl_display, 4, server.renderer);
		if (server.linux_dmabuf) {
			wlr_scene_set_linux_dmabuf_v1(server.scene, server.linux_dmabuf);
			server.has_dmabuf = true;
		}
	}

	server.drm_fd = wlr_renderer_get_drm_fd(server.renderer);
	if (server.drm_fd >= 0 && server.renderer->features.timeline) {
		server.signal_timeline = wlr_drm_syncobj_timeline_create(server.drm_fd);
		if (server.signal_timeline) {
			server.syncobj_mgr = wlr_linux_drm_syncobj_manager_v1_create(
				server.wl_display, 1, server.drm_fd);
			server.has_syncobj = (server.syncobj_mgr != NULL);
		}
	}

	/* Create a single stable virtual headless output for wl_output / xdg_output / XWayland RandR */
	server.headless_output = wlr_headless_add_output(
		server.backend, LWC_HEADLESS_OUT_W, LWC_HEADLESS_OUT_H);
	if (!server.headless_output) {
		wlr_log(WLR_ERROR, "Failed to create headless output");
		goto err_scene;
	}
	wlr_output_set_name(server.headless_output, "LINUX-VIRTUAL-1");
	wlr_output_set_description(server.headless_output, "Android Managed Linux Output");
	{
		struct wlr_output_state state;
		wlr_output_state_init(&state);
		wlr_output_state_set_enabled(&state, true);
		wlr_output_state_set_custom_mode(&state, LWC_HEADLESS_OUT_W, LWC_HEADLESS_OUT_H, 120000);
		wlr_output_state_set_scale(&state, LWC_HEADLESS_OUT_SCALE);
		wlr_output_commit_state(server.headless_output, &state);
		wlr_output_state_finish(&state);
	}
	wlr_output_layout_add(server.output_layout, server.headless_output, 0, 0);

	/* Initialize seat, input, IME, clipboard, xdg-shell, and lazy XWayland */
	lwc_input_init(&server);
	lwc_ime_init(&server);
	lwc_clipboard_init(&server);
	lwc_xdg_init(&server);
	lwc_xwayland_init(&server);

	if (wl_display_add_socket(server.wl_display, server.wayland_display_req) == 0) {
		server.wayland_display_name = server.wayland_display_req;
	} else {
		wlr_log(WLR_ERROR, "Failed to bind requested Wayland socket '%s': %s",
			server.wayland_display_req, strerror(errno));
		goto err_subsystems;
	}

	if (!lwc_ipc_init(&server)) {
		wlr_log(WLR_ERROR, "Failed to initialize IPC socket at '%s'", server.socket_path);
		goto err_subsystems;
	}

	if (!wlr_backend_start(server.backend)) {
		wlr_log(WLR_ERROR, "Failed to start wlr_headless_backend");
		goto err_ipc;
	}

	/* Export compositor sockets to child processes (e.g. XWayland) and env file */
	setenv("WAYLAND_DISPLAY", server.wayland_display_name, 1);
	if (lwc_xwayland_display_name(&server)[0]) {
		setenv("DISPLAY", lwc_xwayland_display_name(&server), 1);
	}
	write_env_file(&server);

	wlr_log(WLR_INFO,
		"robot-linux-compositor ready: WAYLAND_DISPLAY=%s DISPLAY=%s IPC=%s dmabuf=%d syncobj=%d",
		server.wayland_display_name,
		lwc_xwayland_display_name(&server)[0] ? lwc_xwayland_display_name(&server) : "(disabled)",
		server.socket_path,
		server.has_dmabuf ? 1 : 0,
		server.has_syncobj ? 1 : 0);

	server.sigint_source = wl_event_loop_add_signal(
		server.event_loop, SIGINT, handle_term_signal, &server);
	server.sigterm_source = wl_event_loop_add_signal(
		server.event_loop, SIGTERM, handle_term_signal, &server);

	wl_display_run(server.wl_display);
	ret = 0;

	wlr_log(WLR_INFO, "robot-linux-compositor shutting down cleanly");
	if (server.sigint_source) wl_event_source_remove(server.sigint_source);
	if (server.sigterm_source) wl_event_source_remove(server.sigterm_source);

err_ipc:
	server.shutting_down = true;
	remove_env_file(&server);
	lwc_ipc_finish(&server);
err_subsystems:
	server.shutting_down = true;
	lwc_xwayland_finish(&server);
	wl_display_destroy_clients(server.wl_display);
	lwc_xdg_finish(&server);
	lwc_clipboard_finish(&server);
	lwc_ime_finish(&server);
	lwc_input_finish(&server);
err_scene:
	if (server.signal_timeline) {
		wlr_drm_syncobj_timeline_unref(server.signal_timeline);
		server.signal_timeline = NULL;
	}
	wlr_backend_destroy(server.backend);
	server.backend = NULL;
	wlr_scene_node_destroy(&server.scene->tree.node);
	wlr_output_layout_destroy(server.output_layout);
	wlr_allocator_destroy(server.allocator);
err_renderer:
	wlr_renderer_destroy(server.renderer);
err_backend:
	if (server.backend) {
		wlr_backend_destroy(server.backend);
	}
err_display:
	wl_display_destroy(server.wl_display);
	return ret;
}
