#include "robot_wm.h"

#include <errno.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

uint64_t robot_now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

const char *robot_transform_to_str(enum wl_output_transform t) {
	switch (t) {
	case WL_OUTPUT_TRANSFORM_90:          return "90";
	case WL_OUTPUT_TRANSFORM_180:         return "180";
	case WL_OUTPUT_TRANSFORM_270:         return "270";
	case WL_OUTPUT_TRANSFORM_FLIPPED:     return "flipped";
	case WL_OUTPUT_TRANSFORM_FLIPPED_90:  return "flipped-90";
	case WL_OUTPUT_TRANSFORM_FLIPPED_180: return "flipped-180";
	case WL_OUTPUT_TRANSFORM_FLIPPED_270: return "flipped-270";
	case WL_OUTPUT_TRANSFORM_NORMAL:
	default:                              return "normal";
	}
}

const char *robot_fold_mode_to_str(enum robot_fold_mode mode) {
	switch (mode) {
	case ROBOT_FOLD_MODE_OUTER: return "outer";
	case ROBOT_FOLD_MODE_INNER: return "inner";
	case ROBOT_FOLD_MODE_AUTO:
	default:                    return "auto";
	}
}

const char *robot_dpms_mode_to_str(enum robot_dpms_mode mode) {
	switch (mode) {
	case ROBOT_DPMS_OFF:  return "off";
	case ROBOT_DPMS_DOZE: return "doze";
	case ROBOT_DPMS_ON:
	default:              return "on";
	}
}

const char *robot_power_key_mode_to_str(enum robot_power_key_mode mode) {
	switch (mode) {
	case ROBOT_POWER_KEY_BRIDGE: return "bridge";
	case ROBOT_POWER_KEY_LOCAL:
	default:                     return "local";
	}
}

const char *robot_display_control_to_str(enum robot_display_control_mode mode) {
	switch (mode) {
	case ROBOT_DISPLAY_CTRL_ANDROID: return "android";
	case ROBOT_DISPLAY_CTRL_LOCAL:
	default:                         return "local";
	}
}

const char *robot_output_alias(const struct robot_output *out) {
	if (!out) {
		return "none";
	}
	if (out->role == ROBOT_OUTPUT_INNER || out->display_id == 0) {
		return "inner";
	}
	if (out->role == ROBOT_OUTPUT_OUTER || out->display_id == 1) {
		return "outer";
	}
	return "generic";
}

static int handle_term_signal(int sig, void *data) {
	struct robot_server *server = data;
	wlr_log(WLR_INFO, "Received signal %d, shutting down robot-wm", sig);
	wl_display_terminate(server->wl_display);
	return 0;
}

static int handle_hup_signal(int sig, void *data) {
	struct robot_server *server = data;
	(void)sig;
	wlr_log(WLR_INFO, "Received SIGHUP, reloading %s", ROBOT_WM_DEFAULT_FOLD_CONF);
	robot_fold_reload_config(server);
	return 0;
}

static void check_headless_cb(struct wlr_backend *backend, void *data) {
	bool *is_headless = data;
	if (wlr_backend_is_headless(backend)) {
		*is_headless = true;
	}
}

static void spawn_startup_cmd(struct robot_server *server) {
	if (!server->startup_cmd || !server->startup_cmd[0]) {
		return;
	}
	pid_t pid = fork();
	if (pid == 0) {
		setsid();
		execl("/bin/sh", "/bin/sh", "-c", server->startup_cmd, (char *)NULL);
		_exit(127);
	} else if (pid > 0) {
		server->startup_pid = pid;
		wlr_log(WLR_INFO, "Spawned startup command '%s' (pid=%d)",
			server->startup_cmd, (int)pid);
	} else {
		wlr_log(WLR_ERROR, "Failed to fork startup command: %s", strerror(errno));
	}
}

static void terminate_startup_cmd(struct robot_server *server) {
	if (server->startup_pid <= 0) {
		return;
	}
	pid_t pgid = server->startup_pid;
	server->startup_pid = -1;

	if (kill(-pgid, 0) < 0 && errno == ESRCH) {
		return;
	}
	wlr_log(WLR_INFO, "Terminating startup process group pgid=%d", (int)pgid);
	kill(-pgid, SIGTERM);
	kill(pgid, SIGTERM);

	for (int i = 0; i < 30; i++) {
		if (kill(-pgid, 0) < 0 && errno == ESRCH) {
			return;
		}
		struct timespec ts = {.tv_sec = 0, .tv_nsec = 50L * 1000000L};
		nanosleep(&ts, NULL);
	}
	wlr_log(WLR_INFO, "Force-killing lingering startup process group pgid=%d", (int)pgid);
	kill(-pgid, SIGKILL);
	kill(pgid, SIGKILL);
}

static void usage(const char *prog) {
	fprintf(stderr,
		"Usage: %s [options]\n"
		"  -s, --socket <path>       Control socket path (default: $XDG_RUNTIME_DIR/robot-wm.sock)\n"
		"  -c, --startup <cmd>       Shell command to execute after compositor starts\n"
		"  -t, --idle-timeout <sec>  Idle DPMS timeout in seconds (0 = disabled, default: 0)\n"
		"  -W, --width <px>          Default headless output width (default: 1080)\n"
		"  -H, --height <px>         Default headless output height (default: 2520)\n"
		"  -x, --xwayland            Enable lazy XWayland support\n"
		"  -d, --debug               Enable debug logging\n"
		"      --debug-touch         Log every touch event coordinate & target surface\n"
		"      --power-key-bridge    Delegate KEY_POWER-while-on to robot-linux-bridge/Android\n"
		"  -h, --help                Show this help message\n",
		prog);
}

int main(int argc, char *argv[]) {
	enum wlr_log_importance log_level = WLR_INFO;
	const char *socket_override = getenv("ROBOT_WM_SOCKET");
	const char *startup_cmd = NULL;
	int idle_timeout_s = 0; /* Android PowerManagerService owns screen timeout via dpms IPC */
	int headless_w = 1080;
	int headless_h = 2520;
	bool enable_xwayland = false;
	bool debug_touch = false;
	enum robot_power_key_mode power_mode = ROBOT_POWER_KEY_LOCAL;

	const char *env_dt = getenv("ROBOT_WM_DEBUG_TOUCH");
	if (env_dt && (strcmp(env_dt, "1") == 0 || strcmp(env_dt, "true") == 0)) {
		debug_touch = true;
	}

	static const struct option long_opts[] = {
		{"socket", required_argument, NULL, 's'},
		{"startup", required_argument, NULL, 'c'},
		{"idle-timeout", required_argument, NULL, 't'},
		{"width", required_argument, NULL, 'W'},
		{"height", required_argument, NULL, 'H'},
		{"xwayland", no_argument, NULL, 'x'},
		{"debug", no_argument, NULL, 'd'},
		{"debug-touch", no_argument, NULL, 1001},
		{"power-key-bridge", no_argument, NULL, 1002},
		{"help", no_argument, NULL, 'h'},
		{NULL, 0, NULL, 0},
	};

	int opt;
	while ((opt = getopt_long(argc, argv, "s:c:t:W:H:xdh", long_opts, NULL)) != -1) {
		switch (opt) {
		case 's':
			socket_override = optarg;
			break;
		case 'c':
			startup_cmd = optarg;
			break;
		case 't':
			idle_timeout_s = atoi(optarg);
			if (idle_timeout_s < 0) idle_timeout_s = 0;
			break;
		case 'W':
			headless_w = atoi(optarg);
			if (headless_w < 128) headless_w = 1080;
			break;
		case 'H':
			headless_h = atoi(optarg);
			if (headless_h < 128) headless_h = 2520;
			break;
		case 'x':
			enable_xwayland = true;
			break;
		case 'd':
			log_level = WLR_DEBUG;
			break;
		case 1001:
			debug_touch = true;
			break;
		case 1002:
			power_mode = ROBOT_POWER_KEY_BRIDGE;
			break;
		case 'h':
		default:
			usage(argv[0]);
			return opt == 'h' ? 0 : 1;
		}
	}

	wlr_log_init(log_level, NULL);
	signal(SIGPIPE, SIG_IGN);
	signal(SIGCHLD, SIG_IGN);

	struct robot_server server = {0};
	server.next_window_id = 1;
	server.dpms_mode = ROBOT_DPMS_ON;
	server.power_key_mode = power_mode;
	server.idle_timeout_s = idle_timeout_s;
	server.startup_cmd = startup_cmd;
	server.startup_pid = -1;
	server.headless_width = headless_w;
	server.headless_height = headless_h;
	server.enable_xwayland = enable_xwayland;
	server.debug_touch = debug_touch;
	server.logind_inhibit_fd = -1;
	server.ipc_fd = -1;
	server.fold.evdev_fd = -1;

	wl_list_init(&server.outputs);
	wl_list_init(&server.windows);
	wl_list_init(&server.layer_surfaces);
	wl_list_init(&server.idle_inhibitors);
	wl_list_init(&server.pointer_constraint_list);
	wl_list_init(&server.keyboards);
	wl_list_init(&server.touch_devices);
	wl_list_init(&server.switch_devices);
	wl_list_init(&server.ipc_clients);

	const char *runtime_dir = getenv("XDG_RUNTIME_DIR");
	if (!runtime_dir || !runtime_dir[0]) {
		runtime_dir = "/tmp";
	}
	if (socket_override && socket_override[0]) {
		snprintf(server.ipc_socket_path, sizeof(server.ipc_socket_path),
			"%s", socket_override);
	} else {
		snprintf(server.ipc_socket_path, sizeof(server.ipc_socket_path),
			"%s/robot-wm.sock", runtime_dir);
	}

	server.wl_display = wl_display_create();
	if (!server.wl_display) {
		wlr_log(WLR_ERROR, "Failed to create wl_display");
		return 1;
	}
	server.event_loop = wl_display_get_event_loop(server.wl_display);

	server.backend = wlr_backend_autocreate(server.event_loop, &server.session);
	if (!server.backend) {
		wlr_log(WLR_ERROR, "Failed to create wlr_backend");
		goto err_display;
	}

	if (wlr_backend_is_multi(server.backend)) {
		wlr_multi_for_each_backend(server.backend, check_headless_cb, &server.headless_mode);
	} else if (wlr_backend_is_headless(server.backend)) {
		server.headless_mode = true;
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

	/* Scene graph & clean Wayland layer hierarchy */
	server.scene = wlr_scene_create();
	server.output_layout = wlr_output_layout_create(server.wl_display);
	server.scene_layout = wlr_scene_attach_output_layout(server.scene, server.output_layout);

	if (wlr_renderer_get_texture_formats(server.renderer, WLR_BUFFER_CAP_DMABUF) != NULL) {
		struct wlr_linux_dmabuf_v1 *dmabuf = wlr_linux_dmabuf_v1_create_with_renderer(
			server.wl_display, 4, server.renderer);
		if (dmabuf) {
			wlr_scene_set_linux_dmabuf_v1(server.scene, dmabuf);
		}
	}

	int drm_fd = wlr_renderer_get_drm_fd(server.renderer);
	if (drm_fd >= 0 && server.renderer->features.timeline &&
			server.backend->features.timeline) {
		wlr_linux_drm_syncobj_manager_v1_create(server.wl_display, 1, drm_fd);
	}

	server.layer_background = wlr_scene_tree_create(&server.scene->tree);
	server.layer_bottom = wlr_scene_tree_create(&server.scene->tree);
	server.layer_apps = wlr_scene_tree_create(&server.scene->tree);
	server.layer_top = wlr_scene_tree_create(&server.scene->tree);
	server.layer_fullscreen = wlr_scene_tree_create(&server.scene->tree);
	server.layer_overlay = wlr_scene_tree_create(&server.scene->tree);
	server.layer_popups = wlr_scene_tree_create(&server.scene->tree);

	/* Standard Wayland protocols required by Waydroid hwcomposer-wayland & native Linux apps */
	server.presentation = wlr_presentation_create(server.wl_display, server.backend, 2);
	server.screencopy_mgr = wlr_screencopy_manager_v1_create(server.wl_display);
	server.ext_copy_capture_mgr = wlr_ext_image_copy_capture_manager_v1_create(
		server.wl_display, 1);
	server.ext_output_capture_mgr = wlr_ext_output_image_capture_source_manager_v1_create(
		server.wl_display, 1);
	server.xdg_output_mgr = wlr_xdg_output_manager_v1_create(
		server.wl_display, server.output_layout);
	server.idle_notifier = wlr_idle_notifier_v1_create(server.wl_display);
	server.idle_inhibit_mgr = wlr_idle_inhibit_v1_create(server.wl_display);
	server.relative_pointer_mgr = wlr_relative_pointer_manager_v1_create(server.wl_display);
	server.pointer_constraints = wlr_pointer_constraints_v1_create(server.wl_display);

	/* Initialize hardware & shell subsystems */
	robot_fold_init(&server);
	robot_output_init(&server);
	robot_splash_init(&server);
	robot_xdg_init(&server);
	robot_layer_init(&server);
	robot_input_init(&server);
	robot_xwayland_init(&server);

	server.wayland_display_name = wl_display_add_socket_auto(server.wl_display);
	if (!server.wayland_display_name) {
		wlr_log(WLR_ERROR, "Failed to bind Wayland display socket");
		goto err_subsystems;
	}

	if (!robot_ipc_init(&server)) {
		wlr_log(WLR_ERROR, "Failed to initialize control socket at %s", server.ipc_socket_path);
		goto err_subsystems;
	}

	if (!wlr_backend_start(server.backend)) {
		wlr_log(WLR_ERROR, "Failed to start wlr_backend");
		goto err_ipc;
	}

	if (server.headless_mode && wl_list_empty(&server.outputs)) {
		robot_output_ensure_headless(&server, headless_w, headless_h);
	}

	/* Apply active DSI-1/DSI-2 output (scale=1.0, 120Hz) now that outputs are enumerated */
	robot_output_apply_active(&server, false);

	/* Acquire systemd-logind inhibitor so KEY_POWER / lid switch never shuts down Linux */
	robot_logind_init(&server);

	setenv("WAYLAND_DISPLAY", server.wayland_display_name, 1);
	setenv("ROBOT_WM_SOCKET", server.ipc_socket_path, 1);
	setenv("XDG_SESSION_TYPE", "wayland", 1);

	wlr_log(WLR_INFO, "robot-wm 1.0.0 ready: WAYLAND_DISPLAY=%s IPC=%s headless=%s",
		server.wayland_display_name, server.ipc_socket_path,
		server.headless_mode ? "yes" : "no");

	server.sigint_source = wl_event_loop_add_signal(
		server.event_loop, SIGINT, handle_term_signal, &server);
	server.sigterm_source = wl_event_loop_add_signal(
		server.event_loop, SIGTERM, handle_term_signal, &server);
	server.sighup_source = wl_event_loop_add_signal(
		server.event_loop, SIGHUP, handle_hup_signal, &server);

	spawn_startup_cmd(&server);

	wl_display_run(server.wl_display);

	wlr_log(WLR_INFO, "robot-wm event loop exited cleanly");

	terminate_startup_cmd(&server);

	if (server.sigint_source) wl_event_source_remove(server.sigint_source);
	if (server.sigterm_source) wl_event_source_remove(server.sigterm_source);
	if (server.sighup_source) wl_event_source_remove(server.sighup_source);

err_ipc:
	server.shutting_down = true;
	robot_logind_finish(&server);
	robot_ipc_finish(&server);
err_subsystems:
	server.shutting_down = true;
	robot_xwayland_finish(&server);
	wl_display_destroy_clients(server.wl_display);
	robot_xdg_finish(&server);
	robot_splash_finish(&server);
	robot_layer_finish(&server);
	robot_fold_finish(&server);
	robot_output_finish(&server);
	wl_list_remove(&server.new_input.link);
	wl_list_init(&server.new_input.link);
	wlr_backend_destroy(server.backend);
	server.backend = NULL;
	robot_input_finish(&server);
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
	return 0;
}
