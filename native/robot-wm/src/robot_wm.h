#ifndef ROBOT_WM_H
#define ROBOT_WM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/drm.h>
#include <wlr/backend/headless.h>
#include <wlr/backend/libinput.h>
#include <wlr/backend/multi.h>
#include <wlr/backend/session.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_ext_image_capture_source_v1.h>
#include <wlr/types/wlr_ext_image_copy_capture_v1.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_idle_inhibit_v1.h>
#include <wlr/types/wlr_idle_notify_v1.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_linux_dmabuf_v1.h>
#include <wlr/types/wlr_linux_drm_syncobj_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_output_management_v1.h>
#include <wlr/types/wlr_output_power_management_v1.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include <wlr/types/wlr_presentation_time.h>
#include <wlr/types/wlr_relative_pointer_v1.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_screencopy_v1.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_single_pixel_buffer_v1.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_switch.h>
#include <wlr/types/wlr_touch.h>
#include <wlr/types/wlr_viewporter.h>
#include <wlr/types/wlr_virtual_keyboard_v1.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_xdg_activation_v1.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/box.h>
#include <wlr/util/log.h>
#include <xkbcommon/xkbcommon.h>

#define ROBOT_WM_DEFAULT_FOLD_CONF       "/etc/blanc-fold.conf"
#define ROBOT_WM_IPC_MAX_LINE            65536
#define ROBOT_WM_POWER_LONG_MS           600
#define ROBOT_WM_MAX_TOUCH_POINTS        16
#define ROBOT_WM_FOLD_REVEAL_TIMEOUT_MS  250
#define ROBOT_WM_TOUCH_SETTLE_AFTER_REVEAL_MS 120
#define ROBOT_WM_TOUCH_SETTLE_AFTER_ENABLE_MS 180
#define ROBOT_WM_OUTER_LAYOUT_X          4096
#define ROBOT_WM_POWER_WAKE_WATCHDOG_MS  1500

struct robot_server;
struct robot_output;
struct robot_window;
struct robot_layer_surface;
struct robot_ipc_client;

enum robot_output_role {
	ROBOT_OUTPUT_GENERIC = 0,
	ROBOT_OUTPUT_OUTER, /* DSI-1 (6.67", 1080x2520 @ 120Hz, scale 1.0) */
	ROBOT_OUTPUT_INNER, /* DSI-2 (8.09", 2484x2232 rot90 -> 2232x2484 @ 120Hz, scale 1.0) */
};

enum robot_fold_mode {
	ROBOT_FOLD_MODE_AUTO = 0,
	ROBOT_FOLD_MODE_OUTER,
	ROBOT_FOLD_MODE_INNER,
};

enum robot_fold_action {
	ROBOT_FOLD_ACTION_CONTINUE = 0,
	ROBOT_FOLD_ACTION_SLEEP,
	ROBOT_FOLD_ACTION_LOCK,
};

enum robot_fold_sensor_mode {
	ROBOT_SENSOR_ANY = 0,
	ROBOT_SENSOR_BOTH,
	ROBOT_SENSOR_PRIMARY,
	ROBOT_SENSOR_SECONDARY,
};

enum robot_dpms_mode {
	ROBOT_DPMS_ON = 0,
	ROBOT_DPMS_OFF,
	ROBOT_DPMS_DOZE,
};

enum robot_power_key_mode {
	ROBOT_POWER_KEY_LOCAL = 0,  /* Fallback before bridge claims control */
	ROBOT_POWER_KEY_BRIDGE,     /* Forward to Android/bridge; wake immediately if off/doze */
};

enum robot_display_control_mode {
	ROBOT_DISPLAY_CTRL_LOCAL = 0,   /* Boot/fallback: robot-wm drives Hall DRM switching */
	ROBOT_DISPLAY_CTRL_ANDROID,     /* Android Composer drives per-display power via display_power */
};

enum robot_ipc_format {
	ROBOT_IPC_FMT_JSON = 0,
	ROBOT_IPC_FMT_TEXT,
};

struct robot_cutout {
	int x;
	int y;
	int w;
	int h;
};

struct robot_fold_config {
	enum robot_fold_action fold_action;
	bool unfold_wake;
	int debounce_ms;
	enum robot_fold_sensor_mode sensor_mode;
};

struct robot_output {
	struct wl_list link;
	struct robot_server *server;
	struct wlr_output *wlr_output;
	struct wlr_scene_output *scene_output;

	enum robot_output_role role;
	int display_id; /* 0 = inner DSI-2, 1 = outer DSI-1, -1 = unmapped */
	int layout_x;   /* Disjoint scene origin: 0 for DSI-2/generic, 4096 for DSI-1 */
	int layout_y;
	enum robot_dpms_mode power_mode;
	enum robot_dpms_mode android_want_power; /* Android Composer desired power state (separate from physical DRM) */
	float configured_scale;
	enum wl_output_transform configured_transform;
	struct robot_cutout cutout;

	/* Logical usable area in scene coordinates */
	struct wlr_box usable_area;

	/* Sysfs backlight save/restore across DPMS on/doze/off transitions */
	char backlight_dir[128];
	int saved_brightness;
	int doze_brightness;

	/* Frame-synced backlight reveal during fold/power switch (Android ScreenOnBlocker style) */
	bool pending_fold_reveal;
	int reveal_target_w;
	int reveal_target_h;
	uint64_t reveal_wait_seq;
	uint64_t reveal_start_ms;
	/* Post-switch / post-reveal touch settle suppression deadline (monotonic ms) */
	uint64_t touch_suppress_until_ms;

	struct wl_listener frame;
	struct wl_listener request_state;
	struct wl_listener destroy;
};

struct robot_window {
	struct wl_list link; /* server->windows (MRU Z-order: head = top-most) */
	struct robot_server *server;
	uint64_t id;

	struct wlr_xdg_toplevel *xdg_toplevel;
	struct wlr_scene_tree *scene_tree;

	bool mapped;
	bool fullscreen;
	bool is_android;       /* Waydroid base window (single or pinned dual-display) */
	int pinned_display_id; /* -1 = unpinned, 0 = waydroid.display.0 (DSI-2), 1 = waydroid.display.1 (DSI-1) */
	uint64_t commit_seq;   /* Monotonic surface commit counter for stale-buffer-proof reveal */
	pid_t pid;

	/* Last xdg_toplevel configure sent (prevents redundant double configures on fold) */
	int last_cfg_w;
	int last_cfg_h;
	bool last_cfg_fullscreen;
	bool last_cfg_maximized;

	struct wl_listener map;
	struct wl_listener unmap;
	struct wl_listener commit;
	struct wl_listener destroy;
	struct wl_listener request_maximize;
	struct wl_listener request_fullscreen;
	struct wl_listener set_title;
	struct wl_listener set_app_id;
};

struct robot_xdg_popup {
	struct robot_server *server;
	struct wlr_xdg_popup *xdg_popup;
	struct wlr_scene_tree *scene_tree;

	struct wl_listener commit;
	struct wl_listener destroy;
};

struct robot_layer_surface {
	struct wl_list link; /* server->layer_surfaces */
	struct robot_server *server;
	struct wlr_layer_surface_v1 *layer_surface;
	struct wlr_scene_layer_surface_v1 *scene_layer;

	bool mapped;
	enum zwlr_layer_shell_v1_layer layer;
	char *namespace;
	struct wlr_output *last_output;
	float last_cfg_scale;

	struct wl_listener map;
	struct wl_listener unmap;
	struct wl_listener commit;
	struct wl_listener destroy;
	struct wl_listener new_popup;
};

struct robot_decoration {
	struct robot_server *server;
	struct wlr_xdg_toplevel_decoration_v1 *wlr_deco;

	struct wl_listener request_mode;
	struct wl_listener destroy;
};

struct robot_idle_inhibitor {
	struct wl_list link;
	struct robot_server *server;
	struct wlr_idle_inhibitor_v1 *inhibitor;

	struct wl_listener destroy;
};

struct robot_pointer_constraint {
	struct wl_list link;
	struct robot_server *server;
	struct wlr_pointer_constraint_v1 *constraint;

	struct wl_listener destroy;
};

struct robot_keyboard {
	struct wl_list link;
	struct robot_server *server;
	struct wlr_keyboard *wlr_keyboard;

	struct wl_listener modifiers;
	struct wl_listener key;
	struct wl_listener destroy;
};

struct robot_touch_device {
	struct wl_list link;
	struct robot_server *server;
	struct wlr_input_device *device;
	char *target_output_name;

	struct wl_listener destroy;
};

struct robot_switch_device {
	struct wl_list link;
	struct robot_server *server;
	struct wlr_switch *wlr_switch;

	struct wl_listener toggle;
	struct wl_listener destroy;
};

struct robot_touch_point {
	bool active;
	struct wlr_touch *device; /* Owning physical/virtual touch device */
	int32_t raw_id;           /* Device-local touch_id from libinput/wlr_touch */
	int32_t seat_id;          /* Compositor-global unique wl_touch ID */
	struct wlr_surface *surface;
	double sx, sy;
};

struct robot_fold_state {
	struct robot_fold_config cfg;
	enum robot_fold_mode mode;
	bool folded;
	bool hall_lid;
	bool hall_cover;

	int evdev_fd;
	bool has_lid;
	bool has_cover;
	time_t conf_mtime;
	struct wl_event_source *evdev_source;
	struct wl_event_source *debounce_timer;
	struct wl_event_source *fallback_timer;
};

struct robot_splash {
	struct wlr_buffer *logo_buf;
	struct wlr_scene_rect *bg_rect;
	struct wlr_scene_buffer *logo_node;
	bool active;
};

struct robot_ipc_client {
	struct wl_list link;
	struct robot_server *server;
	int fd;
	enum robot_ipc_format fmt;
	struct wl_event_source *read_source;

	char read_buf[ROBOT_WM_IPC_MAX_LINE];
	size_t read_len;
};

struct robot_server {
	struct wl_display *wl_display;
	struct wl_event_loop *event_loop;
	const char *wayland_display_name;

	struct wlr_backend *backend;
	struct wlr_session *session;
	struct wlr_renderer *renderer;
	struct wlr_allocator *allocator;
	struct wlr_compositor *compositor;
	struct wlr_subcompositor *subcompositor;
	struct wlr_data_device_manager *data_device_mgr;

	struct wlr_scene *scene;
	struct wlr_scene_output_layout *scene_layout;
	struct wlr_output_layout *output_layout;

	/* Scene graph layers (bottom to top) */
	struct wlr_scene_tree *layer_background;
	struct wlr_scene_tree *layer_bottom;
	struct wlr_scene_tree *layer_apps;
	struct wlr_scene_tree *layer_top;
	struct wlr_scene_tree *layer_fullscreen;
	struct wlr_scene_tree *layer_overlay;
	struct wlr_scene_tree *layer_popups;

	/* Protocols */
	struct wlr_xdg_shell *xdg_shell;
	struct wlr_layer_shell_v1 *layer_shell;
	struct wlr_xdg_decoration_manager_v1 *xdg_deco_mgr;
	struct wlr_xdg_activation_v1 *xdg_activation;
	struct wlr_screencopy_manager_v1 *screencopy_mgr;
	struct wlr_ext_image_copy_capture_manager_v1 *ext_copy_capture_mgr;
	struct wlr_ext_output_image_capture_source_manager_v1 *ext_output_capture_mgr;
	struct wlr_output_manager_v1 *output_mgr;
	struct wlr_output_power_manager_v1 *output_power_mgr;
	struct wlr_xdg_output_manager_v1 *xdg_output_mgr;
	struct wlr_virtual_keyboard_manager_v1 *virtual_kb_mgr;
	struct wlr_presentation *presentation;
	struct wlr_idle_notifier_v1 *idle_notifier;
	struct wlr_idle_inhibit_manager_v1 *idle_inhibit_mgr;
	struct wlr_relative_pointer_manager_v1 *relative_pointer_mgr;
	struct wlr_pointer_constraints_v1 *pointer_constraints;

	/* Seat & cursor */
	struct wlr_seat *seat;
	struct wlr_cursor *cursor;
	struct wlr_xcursor_manager *cursor_mgr;
	struct wlr_keyboard *synthetic_keyboard;
	struct xkb_context *xkb_ctx;
	struct xkb_keymap *xkb_keymap;

	/* Outputs */
	struct wl_list outputs;
	struct robot_output *active_output;
	enum robot_display_control_mode display_control;
	struct robot_ipc_client *display_control_owner;
	struct wl_event_source *fold_reveal_timer;
	struct wl_event_source *power_wake_watchdog;
	struct wl_listener new_output;
	struct wl_listener output_layout_change;
	struct wl_listener output_mgr_apply;
	struct wl_listener output_mgr_test;
	struct wl_listener output_power_set_mode;

	/* Windows & optional native layers */
	struct wl_list windows;
	uint64_t next_window_id;
	struct robot_window *focused_window;
	struct wl_list layer_surfaces;
	struct robot_layer_surface *focused_layer;

	enum robot_dpms_mode dpms_mode;
	enum robot_power_key_mode power_key_mode;

	struct wl_listener new_xdg_toplevel;
	struct wl_listener new_xdg_popup;
	struct wl_listener new_layer_surface;
	struct wl_listener new_toplevel_decoration;
	struct wl_listener xdg_activation_request;

	/* Idle inhibitors & pointer constraints */
	struct wl_list idle_inhibitors;
	struct wl_listener new_idle_inhibitor;
	struct wl_list pointer_constraint_list;
	struct wlr_pointer_constraint_v1 *active_constraint;
	struct wl_listener new_pointer_constraint;

	/* Input */
	struct wl_list keyboards;
	struct wl_list touch_devices;
	struct wl_list switch_devices;
	struct robot_touch_point touch_points[ROBOT_WM_MAX_TOUCH_POINTS];
	int32_t next_seat_touch_id;
	bool touch_frame_dirty;

	struct wl_listener new_input;
	struct wl_listener new_virtual_keyboard;
	struct wl_listener cursor_motion;
	struct wl_listener cursor_motion_absolute;
	struct wl_listener cursor_button;
	struct wl_listener cursor_axis;
	struct wl_listener cursor_frame;
	struct wl_listener cursor_touch_down;
	struct wl_listener cursor_touch_up;
	struct wl_listener cursor_touch_motion;
	struct wl_listener cursor_touch_cancel;
	struct wl_listener cursor_touch_frame;
	struct wl_listener request_cursor;
	struct wl_listener request_set_selection;

	/* Hardware power button & idle timer */
	bool power_key_down;
	bool power_long_press_fired;
	uint32_t power_press_time_msec;
	struct wl_event_source *power_long_timer;
	int idle_timeout_s;
	struct wl_event_source *idle_timer;

	/* Fold & Stage-2 boot splash */
	struct robot_fold_state fold;
	struct robot_splash splash;

	/* Control IPC socket */
	char ipc_socket_path[108];
	int ipc_fd;
	uint64_t ipc_sock_dev;
	uint64_t ipc_sock_ino;
	struct wl_event_source *ipc_accept_source;
	struct wl_list ipc_clients;

	/* Signals & startup */
	struct wl_event_source *sigint_source;
	struct wl_event_source *sigterm_source;
	struct wl_event_source *sighup_source;
	const char *startup_cmd;
	pid_t startup_pid;
	bool headless_mode;
	int headless_width;
	int headless_height;
	bool enable_xwayland;
	bool debug_touch;
	bool shutting_down;
	int logind_inhibit_fd;

#ifdef HAVE_XWAYLAND
	struct wlr_xwayland *xwayland;
	struct wl_listener xwayland_ready;
	struct wl_listener new_xwayland_surface;
#endif
};

/* Utility */
uint64_t robot_now_ms(void);
const char *robot_transform_to_str(enum wl_output_transform t);
const char *robot_fold_mode_to_str(enum robot_fold_mode mode);
const char *robot_dpms_mode_to_str(enum robot_dpms_mode mode);
const char *robot_power_key_mode_to_str(enum robot_power_key_mode mode);
const char *robot_display_control_to_str(enum robot_display_control_mode mode);
const char *robot_output_alias(const struct robot_output *out);

/* output.c */
void robot_output_init(struct robot_server *server);
void robot_output_finish(struct robot_server *server);
void robot_output_ensure_headless(struct robot_server *server, int width, int height);
struct robot_output *robot_output_find_by_name(struct robot_server *server, const char *name);
struct robot_output *robot_output_find_by_role(struct robot_server *server, enum robot_output_role role);
struct robot_output *robot_output_find_by_display_id(struct robot_server *server, int display_id);
struct robot_output *robot_output_resolve_selector(struct robot_server *server,
	const char *sel, int numeric_id);
void robot_output_apply_active(struct robot_server *server, bool emit_ipc);
bool robot_output_set_dpms_mode(struct robot_server *server,
	enum robot_dpms_mode mode, const char *reason);
bool robot_output_set_display_power(struct robot_server *server, struct robot_output *target,
	enum robot_dpms_mode mode, const char *reason);
bool robot_output_set_display_brightness(struct robot_server *server, struct robot_output *target,
	double norm, int raw_override, int *out_raw, int *out_max, bool *out_deferred);
void robot_output_set_display_control(struct robot_server *server,
	enum robot_display_control_mode mode, struct robot_ipc_client *owner, const char *reason);
void robot_output_on_client_disconnect(struct robot_server *server,
	struct robot_ipc_client *client);
void robot_output_on_pinned_window_destroyed(struct robot_server *server);
void robot_output_arm_power_wake_watchdog(struct robot_server *server);
void robot_output_manager_update(struct robot_server *server);
void robot_output_get_target_size(struct robot_output *out, int *w, int *h, int *refresh_mhz);
void robot_output_get_oriented_size(struct robot_output *out, int *w, int *h);
void robot_output_get_logical_size(struct robot_output *out, int *w, int *h);
void robot_output_reveal_backlight_now(struct robot_server *server, const char *reason);

/* fold.c */
void robot_fold_init(struct robot_server *server);
void robot_fold_finish(struct robot_server *server);
void robot_fold_reload_config(struct robot_server *server);
void robot_fold_handle_switch_toggle(struct robot_server *server,
	enum wlr_switch_type type, enum wlr_switch_state state);
bool robot_fold_set_override(struct robot_server *server, enum robot_fold_mode mode);

/* splash.c */
void robot_splash_init(struct robot_server *server);
void robot_splash_arrange(struct robot_server *server);
void robot_splash_hide(struct robot_server *server);
void robot_splash_finish(struct robot_server *server);

/* xdg.c */
void robot_xdg_init(struct robot_server *server);
void robot_xdg_finish(struct robot_server *server);
void robot_xdg_preconfigure_for_size(struct robot_server *server, int width, int height);
void robot_xdg_arrange_all(struct robot_server *server);
struct robot_window *robot_window_find_by_id(struct robot_server *server, uint64_t id);
struct robot_window *robot_window_find_android(struct robot_server *server);
struct robot_window *robot_window_find_pinned(struct robot_server *server, int display_id);
struct robot_window *robot_window_from_surface(struct robot_server *server,
	struct wlr_surface *surface);
bool robot_window_focus(struct robot_server *server, struct robot_window *win);
bool robot_window_close(struct robot_server *server, struct robot_window *win);
bool robot_wm_focus_android(struct robot_server *server);
void robot_wm_focus_surface(struct robot_server *server, struct wlr_surface *surface);
void robot_wm_refocus_top(struct robot_server *server);

/* layer.c */
void robot_layer_init(struct robot_server *server);
void robot_layer_finish(struct robot_server *server);
void robot_layer_arrange(struct robot_server *server);
struct robot_layer_surface *robot_layer_find_focusable(struct robot_server *server);
struct wlr_scene_tree *robot_layer_tree_for(struct robot_server *server,
	enum zwlr_layer_shell_v1_layer layer);

/* input.c */
void robot_input_init(struct robot_server *server);
void robot_input_finish(struct robot_server *server);
void robot_input_remap_touch_devices(struct robot_server *server);
void robot_input_disable_all_touch_devices(struct robot_server *server);
void robot_input_suppress_output_touch(struct robot_output *out, uint64_t duration_ms);
void robot_input_clear_surface_touches(struct robot_server *server, struct wlr_surface *surface);
void robot_input_cancel_all_touches(struct robot_server *server);
void robot_input_notify_activity(struct robot_server *server);
void robot_input_update_idle_inhibit(struct robot_server *server);
bool robot_input_is_idle_inhibited(struct robot_server *server);
void robot_input_set_idle_timeout(struct robot_server *server, int seconds);
bool robot_input_send_key(struct robot_server *server, uint32_t keycode,
	int pressed_state, uint32_t modifiers);
void robot_input_surface_at(struct robot_server *server, double lx, double ly,
	struct wlr_surface **surface_out, double *sx_out, double *sy_out);
void robot_input_update_pointer_constraint(struct robot_server *server,
	struct wlr_surface *focused_surface);

/* ipc.c */
bool robot_ipc_init(struct robot_server *server);
void robot_ipc_finish(struct robot_server *server);
void robot_ipc_broadcast_fold(struct robot_server *server);
void robot_ipc_broadcast_dpms(struct robot_server *server, enum robot_dpms_mode mode,
	const char *reason);
void robot_ipc_broadcast_display_power(struct robot_server *server, struct robot_output *out,
	enum robot_dpms_mode mode, const char *reason);
void robot_ipc_broadcast_hw_key(struct robot_server *server, const char *key,
	const char *action, uint32_t keycode, uint64_t timestamp_ms);
void robot_ipc_broadcast_windows(struct robot_server *server);

/* logind.c */
void robot_logind_init(struct robot_server *server);
void robot_logind_finish(struct robot_server *server);

/* xwayland.c */
void robot_xwayland_init(struct robot_server *server);
void robot_xwayland_finish(struct robot_server *server);

#endif /* ROBOT_WM_H */
