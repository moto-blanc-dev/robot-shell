#ifndef LWC_H
#define LWC_H

#include "linux_wm_proto.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/headless.h>
#include <wlr/render/allocator.h>
#include <wlr/render/dmabuf.h>
#include <wlr/render/drm_syncobj.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_alpha_modifier_v1.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_linux_dmabuf_v1.h>
#include <wlr/types/wlr_linux_drm_syncobj_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_presentation_time.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_single_pixel_buffer_v1.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_text_input_v3.h>
#include <wlr/types/wlr_viewporter.h>
#include <wlr/types/wlr_xdg_activation_v1.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_xdg_dialog_v1.h>
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/types/wlr_xdg_toplevel_icon_v1.h>
#include <wlr/util/box.h>
#include <wlr/util/log.h>
#include <xkbcommon/xkbcommon.h>

#ifdef HAVE_XWAYLAND
#include <wlr/xwayland.h>
#endif

#define LWC_MAX_TOUCH_POINTS    16
#define LWC_IPC_FD_QUEUE_CAP    64
#define LWC_HEADLESS_OUT_W      5120
#define LWC_HEADLESS_OUT_H      5120
#define LWC_HEADLESS_OUT_SCALE  2.0f

struct lwc_server;
struct lwc_window;
struct lwc_popup;
struct lwc_target;

/* --- Swapchain & Render Target --- */

enum lwc_slot_state {
	LWC_SLOT_UNUSED = 0,
	LWC_SLOT_IDLE,
	LWC_SLOT_IN_FLIGHT,
	LWC_SLOT_WAITING_FENCE,
};

struct lwc_slot_desc {
	uint32_t slot_id;
	uint32_t drm_fourcc;
	uint64_t modifier;
	uint32_t n_planes;
	uint32_t stride[LINUX_WM_MAX_DMABUF_PLANES];
	uint32_t offset[LINUX_WM_MAX_DMABUF_PLANES];
	int fd[LINUX_WM_MAX_DMABUF_PLANES];
};

struct lwc_swapchain_slot {
	struct lwc_target *target;
	uint32_t slot_id;
	enum lwc_slot_state state;
	bool is_shm;
	struct wlr_buffer *buffer;
	int release_fence_fd;
	struct wl_event_source *fence_source;
};

struct lwc_swapchain {
	uint32_t generation;
	int width;
	int height;
	uint32_t num_slots;
	uint32_t next_slot_hint;
	struct lwc_swapchain_slot slots[LINUX_WM_MAX_SWAPCHAIN_SLOTS];
	struct wlr_buffer *shm_scratch;
};

struct lwc_subsurface_tracker {
	struct wl_list link; /* target->subsurfaces */
	struct lwc_target *target;
	struct wlr_surface *surface;
	struct wl_listener commit;
	struct wl_listener new_subsurface;
	struct wl_listener destroy;
};

struct lwc_target {
	struct lwc_server *server;
	uint32_t win_id;
	uint32_t popup_id;
	struct wlr_scene_tree *scene_tree;

	double scale;
	bool is_xwayland;
	int logical_w;
	int logical_h;
	int phys_w;
	int phys_h;

	bool suspended;
	bool dirty;

	struct lwc_swapchain swapchain;
	struct wl_event_source *render_idle;
	struct wl_event_source *fallback_frame_timer;
	struct wl_list subsurfaces;
};

/* --- Windows & Popups --- */

struct lwc_window {
	struct wl_list link; /* server->windows */
	struct lwc_server *server;
	uint32_t id;
	uint32_t parent_win_id;

	bool is_xwayland;
	bool is_modal;
	bool mapped;
	bool announced;
	bool focused;
	bool freeform;
	bool configured_by_android;

	pid_t pid;
	char *app_id;
	char *title;
	char *icon_png_b64;

	int min_w, min_h;
	int max_w, max_h;
	int init_w, init_h;

	int last_cfg_w, last_cfg_h;
	double last_cfg_scale;
	bool last_cfg_focused;
	bool last_cfg_suspended;

	struct lwc_target target;

	/* Wayland xdg_toplevel */
	struct wlr_xdg_toplevel *xdg_toplevel;
	struct wlr_xdg_dialog_v1 *xdg_dialog;
	struct wl_listener map;
	struct wl_listener unmap;
	struct wl_listener commit;
	struct wl_listener destroy;
	struct wl_listener request_maximize;
	struct wl_listener request_fullscreen;
	struct wl_listener set_title;
	struct wl_listener set_app_id;
	struct wl_listener set_parent;
	struct wl_listener dialog_set_modal;
	struct wl_listener dialog_destroy;

#ifdef HAVE_XWAYLAND
	struct wlr_xwayland_surface *xsurface;
	bool x_associated;
	struct wl_listener x_associate;
	struct wl_listener x_dissociate;
	struct wl_listener x_map;
	struct wl_listener x_unmap;
	struct wl_listener x_commit;
	struct wl_listener x_destroy;
	struct wl_listener x_request_configure;
	struct wl_listener x_request_activate;
	struct wl_listener x_request_maximize;
	struct wl_listener x_request_fullscreen;
	struct wl_listener x_set_title;
	struct wl_listener x_set_class;
	struct wl_listener x_set_parent;
	struct wl_listener x_set_hints;
	struct wl_listener x_set_size_hints;
	struct wl_listener x_set_icon;
	struct wl_listener x_map_request;
#endif
};

struct lwc_popup {
	struct wl_list link; /* server->popups */
	struct lwc_server *server;
	uint32_t id; /* > 0 when detached for Phase 3 freeform */
	struct lwc_window *parent_win;
	uint32_t parent_win_id;

	bool is_xwayland;
	bool detached;
	bool announced;
	bool mapped;

	int rel_x, rel_y;
	int width, height;

	struct wlr_scene_tree *scene_tree;
	struct lwc_target target;

	/* Wayland xdg_popup */
	struct wlr_xdg_popup *xdg_popup;
	struct wl_listener map;
	struct wl_listener unmap;
	struct wl_listener commit;
	struct wl_listener reposition;
	struct wl_listener destroy;

#ifdef HAVE_XWAYLAND
	struct wlr_xwayland_surface *xsurface;
	bool x_associated;
	struct wl_listener x_associate;
	struct wl_listener x_dissociate;
	struct wl_listener x_map;
	struct wl_listener x_unmap;
	struct wl_listener x_commit;
	struct wl_listener x_request_configure;
	struct wl_listener x_set_geometry;
	struct wl_listener x_destroy;
#endif
};

/* --- Touch, IME & Clipboard --- */

struct lwc_touch_point {
	bool active;
	int32_t touch_id;
	uint32_t win_id;
	uint32_t popup_id;
	struct wlr_surface *surface;
	double last_sx;
	double last_sy;
};

struct lwc_text_input {
	struct wl_list link; /* server->text_inputs */
	struct lwc_server *server;
	struct wlr_text_input_v3 *ti;
	uint32_t last_emitted_serial;
	bool has_emitted_serial;

	struct wl_listener enable;
	struct wl_listener commit;
	struct wl_listener disable;
	struct wl_listener destroy;
};

struct lwc_text_input_v1 {
	struct wl_list link; /* server->text_inputs_v1 */
	struct lwc_server *server;
	struct wl_resource *resource;
	struct wlr_surface *surface;
	struct wl_listener surface_destroy;
	bool surface_listening;

	bool active;
	bool pending_activate;
	bool panel_hidden;
	uint32_t serial;

	uint32_t content_hint;
	uint32_t content_purpose;
	int32_t cursor_x;
	int32_t cursor_y;
	int32_t cursor_w;
	int32_t cursor_h;

	char *surrounding_text;
	uint32_t surrounding_cursor;
	uint32_t surrounding_anchor;
	bool has_surrounding;
};

struct lwc_clipboard_reader {
	struct lwc_server *server;
	int fd;
	struct wl_event_source *source;
	struct wl_event_source *timeout;
	char *buf;
	size_t len;
	size_t cap;
	char **mime_types;
	size_t num_mimes;
};

/* --- IPC --- */

struct lwc_ipc_client {
	struct lwc_server *server;
	int fd;
	struct wl_event_source *read_source;
	uint8_t *rx_buf;
	size_t rx_cap;
	size_t rx_len;
	int rx_fds[LWC_IPC_FD_QUEUE_CAP];
	size_t rx_fd_count;
};

/* --- Main Server --- */

struct lwc_server {
	struct wl_display *wl_display;
	struct wl_event_loop *event_loop;
	const char *wayland_display_name;
	char wayland_display_req[64];
	char socket_path[256];
	char env_file_path[256];
	char render_node_path[256];

	struct wlr_backend *backend;
	struct wlr_renderer *renderer;
	struct wlr_allocator *allocator;
	struct wlr_compositor *compositor;
	struct wlr_subcompositor *subcompositor;
	struct wlr_data_device_manager *data_device_mgr;

	struct wlr_scene *scene;
	struct wlr_scene_tree *windows_tree;
	struct wlr_scene_tree *detached_popups_tree;
	struct wlr_output_layout *output_layout;
	struct wlr_output *headless_output;

	struct wlr_linux_dmabuf_v1 *linux_dmabuf;
	struct wlr_linux_drm_syncobj_manager_v1 *syncobj_mgr;
	struct wlr_drm_syncobj_timeline *signal_timeline;
	uint64_t signal_point;
	int drm_fd;
	bool has_dmabuf;
	bool has_syncobj;

	/* Protocols */
	struct wlr_xdg_shell *xdg_shell;
	struct wlr_xdg_decoration_manager_v1 *xdg_deco_mgr;
	struct wlr_xdg_activation_v1 *xdg_activation;
	struct wlr_xdg_wm_dialog_v1 *xdg_dialog_mgr;
	struct wlr_xdg_toplevel_icon_manager_v1 *xdg_icon_mgr;
	struct wlr_xdg_output_manager_v1 *xdg_output_mgr;
	struct wlr_text_input_manager_v3 *text_input_mgr;
	struct wl_global *text_input_v1_global;
	struct wlr_presentation *presentation;
	struct wlr_alpha_modifier_v1 *alpha_modifier;

	/* Seat & synthetic keyboard */
	struct wlr_seat *seat;
	struct wlr_keyboard keyboard;
	bool keyboard_inited;
	struct xkb_context *xkb_ctx;
	struct xkb_keymap *xkb_keymap;
	struct wl_event_source *keymap_restore_timer;
	bool using_temp_keymap;
	bool temp_keymap_has_base;
	bool back_swallowed_by_popup;
	struct lwc_touch_point touch_points[LWC_MAX_TOUCH_POINTS];
	struct wlr_surface *pointer_surface;
	uint32_t pointer_win_id;
	uint32_t pointer_popup_id;

	/* Windows & popups */
	struct wl_list windows;
	struct wl_list popups;
	uint32_t next_win_id;
	uint32_t next_popup_id;
	struct lwc_window *focused_window;
	struct wlr_surface *focused_surface;

	/* Listeners */
	struct wl_listener new_xdg_toplevel;
	struct wl_listener new_xdg_popup;
	struct wl_listener new_toplevel_decoration;
	struct wl_listener xdg_activation_request;
	struct wl_listener new_xdg_dialog;
	struct wl_listener xdg_set_icon;
	struct wl_listener new_text_input;
	struct wl_listener request_set_selection;
	struct wl_listener set_selection;

	/* IME */
	struct wl_list text_inputs;
	struct lwc_text_input *active_text_input;
	struct wl_list text_inputs_v1;
	struct lwc_text_input_v1 *active_text_input_v1;
	bool ime_enabled_reported;
	uint32_t ime_win_id_reported;

	/* Clipboard */
	struct lwc_clipboard_reader *clip_reader;
	uint32_t clipboard_serial;

	/* IPC */
	int ipc_listen_fd;
	struct wl_event_source *ipc_accept_source;
	struct lwc_ipc_client *ipc_client;

	/* Signals & lifecycle */
	struct wl_event_source *sigint_source;
	struct wl_event_source *sigterm_source;
	double last_scale;
	bool enable_xwayland;
	bool shutting_down;

#ifdef HAVE_XWAYLAND
	struct wlr_xwayland *xwayland;
	struct wl_listener xwayland_ready;
	struct wl_listener new_xwayland_surface;
	int last_xft_dpi;
#endif
};

/* --- Utility --- */
uint64_t lwc_now_ms(void);
void lwc_surface_notify_output_scale(struct lwc_server *server,
	struct wlr_surface *root, double scale);

/* --- swapchain.c --- */
void lwc_target_init(struct lwc_target *target, struct lwc_server *server,
	uint32_t win_id, uint32_t popup_id, struct wlr_scene_tree *scene_tree,
	bool is_xwayland);
void lwc_target_finish(struct lwc_target *target);
void lwc_target_attach_surface(struct lwc_target *target, struct wlr_surface *surface);
void lwc_target_detach_surfaces(struct lwc_target *target);
void lwc_target_mark_dirty(struct lwc_target *target);
void lwc_target_set_suspended(struct lwc_target *target, bool suspended);
bool lwc_target_register_swapchain(struct lwc_target *target,
	uint32_t generation, int width, int height, bool is_shm,
	const struct lwc_slot_desc *slots, uint32_t num_slots);
void lwc_target_teardown_swapchain(struct lwc_target *target);
void lwc_target_release_slot(struct lwc_target *target,
	uint32_t generation, uint32_t slot_id, int release_fence_fd);

/* --- xdg.c --- */
void lwc_xdg_init(struct lwc_server *server);
void lwc_xdg_finish(struct lwc_server *server);
struct lwc_window *lwc_window_find_by_id(struct lwc_server *server, uint32_t win_id);
struct lwc_window *lwc_window_from_surface(struct lwc_server *server,
	struct wlr_surface *surface);
struct lwc_popup *lwc_popup_find_by_id(struct lwc_server *server, uint32_t popup_id);
struct lwc_target *lwc_find_target(struct lwc_server *server,
	uint32_t win_id, uint32_t popup_id);
struct wlr_surface *lwc_window_root_surface(const struct lwc_window *win);
struct wlr_surface *lwc_popup_root_surface(const struct lwc_popup *popup);
void lwc_window_configure(struct lwc_window *win, int phys_w, int phys_h,
	double scale, bool focused, bool suspended, bool freeform);
void lwc_window_set_focus(struct lwc_server *server, struct lwc_window *win, bool focused);
void lwc_window_close(struct lwc_window *win, bool force);
void lwc_popup_dismiss(struct lwc_popup *popup);
void lwc_focus_surface(struct lwc_server *server, struct wlr_surface *surface,
	struct lwc_window *win);
void lwc_window_notify_mapped_all(struct lwc_server *server);
void lwc_window_teardown_all_swapchains(struct lwc_server *server);
void lwc_window_detach_popups_of(struct lwc_server *server, struct lwc_window *win);

/* --- xwayland.c --- */
void lwc_xwayland_init(struct lwc_server *server);
void lwc_xwayland_finish(struct lwc_server *server);
const char *lwc_xwayland_display_name(const struct lwc_server *server);
void lwc_xwayland_update_dpi(struct lwc_server *server, double scale);
void lwc_xwayland_configure_window(struct lwc_window *win);
void lwc_xwayland_activate_window(struct lwc_window *win, bool active);
void lwc_xwayland_raise_window(struct lwc_window *win);
void lwc_xwayland_close_window(struct lwc_window *win);
void lwc_xwayland_dismiss_popup(struct lwc_popup *popup);

/* --- input.c --- */
void lwc_input_init(struct lwc_server *server);
void lwc_input_finish(struct lwc_server *server);
void lwc_input_clear_surface(struct lwc_server *server, struct wlr_surface *surface);
void lwc_input_handle_touch(struct lwc_server *server, uint32_t win_id, uint32_t popup_id,
	const char *action, int32_t touch_id, double x, double y, uint32_t time_ms);
void lwc_input_handle_pointer(struct lwc_server *server, uint32_t win_id, uint32_t popup_id,
	const char *action, bool has_coords, double x, double y, uint32_t button, bool pressed,
	const char *axis, double axis_value, int32_t axis_discrete, uint32_t time_ms);
void lwc_input_handle_key(struct lwc_server *server, uint32_t win_id,
	uint32_t keycode, bool pressed, int32_t mods_depressed, uint32_t mods_latched,
	uint32_t mods_locked, uint32_t group, uint32_t time_ms);
void lwc_input_inject_text_fallback(struct lwc_server *server, const char *utf8);
void lwc_input_inject_backspace_delete(struct lwc_server *server,
	uint32_t before_chars, uint32_t after_chars);

/* --- ime.c --- */
void lwc_ime_init(struct lwc_server *server);
void lwc_ime_finish(struct lwc_server *server);
void lwc_ime_on_focus_change(struct lwc_server *server,
	struct wlr_surface *old_surface, struct wlr_surface *new_surface);
void lwc_ime_replay_state(struct lwc_server *server);
void lwc_ime_handle_commit(struct lwc_server *server, uint32_t win_id, const char *text);
void lwc_ime_handle_preedit(struct lwc_server *server, uint32_t win_id, const char *text,
	int32_t cursor_begin, int32_t cursor_end);
void lwc_ime_handle_delete_surrounding(struct lwc_server *server, uint32_t win_id,
	uint32_t before_bytes, uint32_t after_bytes,
	uint32_t before_chars, uint32_t after_chars);

/* --- clipboard.c --- */
void lwc_clipboard_init(struct lwc_server *server);
void lwc_clipboard_finish(struct lwc_server *server);
void lwc_clipboard_set_from_android(struct lwc_server *server,
	const char *const *mime_types, size_t num_mimes, const char *text);

/* --- icon.c --- */
char *lwc_icon_encode_rgba_png_b64(const uint8_t *rgba, uint32_t width, uint32_t height);
char *lwc_icon_encode_argb32_png_b64(const uint32_t *argb, uint32_t width, uint32_t height);
char *lwc_icon_from_wlr_buffer_b64(struct wlr_buffer *buffer);

/* --- ipc.c --- */
bool lwc_ipc_init(struct lwc_server *server);
void lwc_ipc_finish(struct lwc_server *server);
void lwc_ipc_send_hello(struct lwc_server *server);
void lwc_ipc_send_window_created(struct lwc_server *server, const struct lwc_window *win);
void lwc_ipc_send_window_updated(struct lwc_server *server, const struct lwc_window *win,
	bool icon_changed);
void lwc_ipc_send_window_destroyed(struct lwc_server *server, uint32_t win_id);
void lwc_ipc_send_window_activate_request(struct lwc_server *server, uint32_t win_id);
void lwc_ipc_send_frame_ready(struct lwc_server *server, uint32_t win_id, uint32_t popup_id,
	uint32_t generation, uint32_t slot, int width, int height, int acquire_fence_fd);
void lwc_ipc_send_popup_created(struct lwc_server *server, const struct lwc_popup *popup);
void lwc_ipc_send_popup_repositioned(struct lwc_server *server, const struct lwc_popup *popup);
void lwc_ipc_send_popup_destroyed(struct lwc_server *server, uint32_t popup_id,
	uint32_t parent_win_id);
void lwc_ipc_send_ime_state(struct lwc_server *server, uint32_t win_id, bool enabled,
	bool show_keyboard, uint32_t content_hint, uint32_t content_purpose,
	int cursor_x, int cursor_y, int cursor_w, int cursor_h,
	const char *surrounding_text, uint32_t surrounding_cursor, uint32_t surrounding_anchor);
void lwc_ipc_send_clipboard_changed(struct lwc_server *server,
	const char *const *mime_types, size_t num_mimes, const char *text, uint32_t serial);

#endif /* LWC_H */
