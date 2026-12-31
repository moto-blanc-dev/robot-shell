#include "robot_wm.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static int detect_pinned_display_id(const struct wlr_xdg_toplevel *tl) {
	if (!tl || !tl->app_id) {
		return -1;
	}
	if (strcmp(tl->app_id, "waydroid.display.0") == 0) {
		return 0; /* Inner DSI-2 (2232x2484 @ (0,0)) */
	}
	if (strcmp(tl->app_id, "waydroid.display.1") == 0) {
		return 1; /* Outer DSI-1 (1080x2520 @ (4096,0)) */
	}
	return -1;
}

static bool detect_is_android_window(const struct wlr_xdg_toplevel *tl) {
	if (!tl) {
		return false;
	}
	if (detect_pinned_display_id(tl) >= 0) {
		return true;
	}
	if (tl->app_id && strcasestr(tl->app_id, "waydroid") != NULL) {
		return true;
	}
	if (tl->title && strcasestr(tl->title, "waydroid") != NULL) {
		return true;
	}
	return false;
}

static struct robot_output *target_output_for_window(struct robot_server *server,
		const struct robot_window *win) {
	if (win && win->pinned_display_id >= 0) {
		struct robot_output *pinned =
			robot_output_find_by_display_id(server, win->pinned_display_id);
		if (pinned) {
			return pinned;
		}
	}
	return server->active_output;
}

static void configure_window_geometry(struct robot_server *server, struct robot_window *win,
		bool force_configure) {
	struct robot_output *out = target_output_for_window(server, win);
	if (!win || !win->xdg_toplevel || !out) {
		return;
	}
	int lw = 0, lh = 0;
	robot_output_get_logical_size(out, &lw, &lh);
	if (lw <= 0 || lh <= 0) {
		return;
	}

	/*
	 * Pinned dual-display Android windows stay locked to their panel's fixed disjoint
	 * scene origin and exact 1:1 resolution (DSI-2: (0,0) 2232x2484, DSI-1: (4096,0) 1080x2520).
	 * Unpinned native Linux Wayland apps follow the currently active output.
	 */
	struct wlr_box box;
	if (win->pinned_display_id >= 0 || win->fullscreen || win->is_android ||
			out->usable_area.width <= 0 || out->usable_area.height <= 0) {
		box = (struct wlr_box){
			.x = out->layout_x,
			.y = out->layout_y,
			.width = lw,
			.height = lh,
		};
	} else {
		box = out->usable_area;
	}

	struct wlr_scene_tree *target_layer = (win->fullscreen && !win->is_android)
		? server->layer_fullscreen : server->layer_apps;
	if (win->scene_tree->node.parent != target_layer) {
		wlr_scene_node_reparent(&win->scene_tree->node, target_layer);
	}
	wlr_scene_node_set_position(&win->scene_tree->node, box.x, box.y);

	/*
	 * Notify output & scale: send enter(new) BEFORE leave(old) so client
	 * outputs_entered never dips to 0 during a fold switch!
	 */
	if (win->xdg_toplevel->base && win->xdg_toplevel->base->surface) {
		struct wlr_surface *surf = win->xdg_toplevel->base->surface;
		float out_scale = out->wlr_output->scale > 0.0f ? out->wlr_output->scale : out->configured_scale;
		if (out_scale <= 0.0f) out_scale = 1.0f;
		wlr_surface_send_enter(surf, out->wlr_output);
		struct robot_output *other_out;
		wl_list_for_each(other_out, &server->outputs, link) {
			if (other_out != out && other_out->wlr_output) {
				wlr_surface_send_leave(surf, other_out->wlr_output);
			}
		}
		wlr_fractional_scale_v1_notify_scale(surf, out_scale);
		wlr_surface_set_preferred_buffer_scale(surf, (int32_t)ceilf(out_scale));
	}

	bool want_fs = win->fullscreen || win->is_android;
	bool want_max = !want_fs;
	bool changed = force_configure ||
		win->last_cfg_w != box.width ||
		win->last_cfg_h != box.height ||
		win->last_cfg_fullscreen != want_fs ||
		win->last_cfg_maximized != want_max;

	if (changed) {
		win->last_cfg_w = box.width;
		win->last_cfg_h = box.height;
		win->last_cfg_fullscreen = want_fs;
		win->last_cfg_maximized = want_max;

		wlr_xdg_toplevel_set_fullscreen(win->xdg_toplevel, want_fs);
		wlr_xdg_toplevel_set_maximized(win->xdg_toplevel, want_max);
		wlr_xdg_toplevel_set_tiled(win->xdg_toplevel,
			WLR_EDGE_TOP | WLR_EDGE_BOTTOM | WLR_EDGE_LEFT | WLR_EDGE_RIGHT);
		wlr_xdg_toplevel_set_bounds(win->xdg_toplevel, box.width, box.height);
		wlr_xdg_toplevel_set_size(win->xdg_toplevel, box.width, box.height);
	}
}

/*
 * Pre-send new display dimensions BEFORE blocking DRM modeset during a local fold switch
 * (skipped for pinned dual-display Android windows, whose dimensions never change!).
 */
void robot_xdg_preconfigure_for_size(struct robot_server *server, int width, int height) {
	if (width <= 0 || height <= 0) {
		return;
	}
	struct robot_window *win;
	wl_list_for_each(win, &server->windows, link) {
		if (!win->mapped || !win->xdg_toplevel || win->pinned_display_id >= 0) {
			continue;
		}
		bool want_fs = win->fullscreen || win->is_android;
		bool want_max = !want_fs;
		if (win->last_cfg_w == width && win->last_cfg_h == height &&
				win->last_cfg_fullscreen == want_fs &&
				win->last_cfg_maximized == want_max) {
			continue;
		}
		win->last_cfg_w = width;
		win->last_cfg_h = height;
		win->last_cfg_fullscreen = want_fs;
		win->last_cfg_maximized = want_max;

		wlr_xdg_toplevel_set_fullscreen(win->xdg_toplevel, want_fs);
		wlr_xdg_toplevel_set_maximized(win->xdg_toplevel, want_max);
		wlr_xdg_toplevel_set_tiled(win->xdg_toplevel,
			WLR_EDGE_TOP | WLR_EDGE_BOTTOM | WLR_EDGE_LEFT | WLR_EDGE_RIGHT);
		wlr_xdg_toplevel_set_bounds(win->xdg_toplevel, width, height);
		wlr_xdg_toplevel_set_size(win->xdg_toplevel, width, height);
	}
}

void robot_xdg_arrange_all(struct robot_server *server) {
	struct robot_window *win;
	wl_list_for_each(win, &server->windows, link) {
		if (!win->mapped) {
			continue;
		}
		configure_window_geometry(server, win, false);
		wlr_scene_node_set_enabled(&win->scene_tree->node, true);
	}
}

struct robot_window *robot_window_find_by_id(struct robot_server *server, uint64_t id) {
	struct robot_window *win;
	wl_list_for_each(win, &server->windows, link) {
		if (win->id == id) {
			return win;
		}
	}
	return NULL;
}

struct robot_window *robot_window_find_pinned(struct robot_server *server, int display_id) {
	if (display_id < 0) {
		return NULL;
	}
	struct robot_window *win;
	wl_list_for_each(win, &server->windows, link) {
		if (win->mapped && win->pinned_display_id == display_id) {
			return win;
		}
	}
	return NULL;
}

struct robot_window *robot_window_find_android(struct robot_server *server) {
	if (server->active_output && server->active_output->display_id >= 0) {
		struct robot_window *pinned =
			robot_window_find_pinned(server, server->active_output->display_id);
		if (pinned) {
			return pinned;
		}
	}
	struct robot_window *win;
	wl_list_for_each(win, &server->windows, link) {
		if (win->mapped && win->is_android) {
			return win;
		}
	}
	return NULL;
}

struct robot_window *robot_window_from_surface(struct robot_server *server,
		struct wlr_surface *surface) {
	if (!surface) {
		return NULL;
	}
	struct wlr_surface *root = wlr_surface_get_root_surface(surface);
	struct robot_window *win;
	wl_list_for_each(win, &server->windows, link) {
		if (win->xdg_toplevel && win->xdg_toplevel->base &&
				win->xdg_toplevel->base->surface == root) {
			return win;
		}
	}
	return NULL;
}

void robot_wm_focus_surface(struct robot_server *server, struct wlr_surface *surface) {
	struct wlr_surface *prev = server->seat->keyboard_state.focused_surface;
	if (prev == surface) {
		return;
	}

	if (prev) {
		struct robot_window *prev_win = robot_window_from_surface(server, prev);
		if (prev_win && prev_win->xdg_toplevel) {
			wlr_xdg_toplevel_set_activated(prev_win->xdg_toplevel, false);
		}
	}

	if (!surface) {
		wlr_seat_keyboard_notify_clear_focus(server->seat);
		server->focused_window = NULL;
		server->focused_layer = NULL;
		robot_input_update_pointer_constraint(server, NULL);
		return;
	}

	struct robot_window *win = robot_window_from_surface(server, surface);
	if (win) {
		server->focused_window = win;
		server->focused_layer = NULL;
		wlr_xdg_toplevel_set_activated(win->xdg_toplevel, true);
	} else {
		server->focused_window = NULL;
	}

	struct wlr_keyboard *kb = wlr_seat_get_keyboard(server->seat);
	if (kb) {
		wlr_seat_keyboard_notify_enter(server->seat, surface,
			kb->keycodes, kb->num_keycodes, &kb->modifiers);
	} else {
		wlr_seat_keyboard_notify_enter(server->seat, surface, NULL, 0, NULL);
	}
	robot_input_update_pointer_constraint(server, surface);
}

static bool window_visible_on_active_output(struct robot_server *server,
		const struct robot_window *win) {
	if (!win || !win->mapped) {
		return false;
	}
	if (win->pinned_display_id < 0 || !server->active_output ||
			server->active_output->display_id < 0) {
		return true;
	}
	return win->pinned_display_id == server->active_output->display_id;
}

void robot_wm_refocus_top(struct robot_server *server) {
	/* 1. Exclusive keyboard layer surface (if any native overlay requests exclusive input) */
	struct robot_layer_surface *layer = robot_layer_find_focusable(server);
	if (layer && layer->mapped) {
		server->focused_layer = layer;
		robot_wm_focus_surface(server, layer->layer_surface->surface);
		return;
	}

	/* 2. Top-most mapped window visible on active output (native Linux apps above active Android display) */
	struct robot_window *win;
	wl_list_for_each(win, &server->windows, link) {
		if (window_visible_on_active_output(server, win)) {
			robot_wm_focus_surface(server, win->xdg_toplevel->base->surface);
			return;
		}
	}

	/* 3. Fallback to any mapped window if active output has no dedicated surface yet */
	wl_list_for_each(win, &server->windows, link) {
		if (win->mapped) {
			robot_wm_focus_surface(server, win->xdg_toplevel->base->surface);
			return;
		}
	}

	robot_wm_focus_surface(server, NULL);
}

bool robot_window_focus(struct robot_server *server, struct robot_window *win) {
	if (!win || !win->mapped) {
		return false;
	}

	/* Move focused window to MRU head and raise cleanly to top of its scene layer */
	wl_list_remove(&win->link);
	wl_list_insert(&server->windows, &win->link);

	wlr_scene_node_set_enabled(&win->scene_tree->node, true);
	wlr_scene_node_raise_to_top(&win->scene_tree->node);
	configure_window_geometry(server, win, false);

	robot_wm_refocus_top(server);
	robot_ipc_broadcast_windows(server);
	return true;
}

bool robot_wm_focus_android(struct robot_server *server) {
	struct robot_window *android = robot_window_find_android(server);
	if (!android) {
		return false;
	}
	return robot_window_focus(server, android);
}

bool robot_window_close(struct robot_server *server, struct robot_window *win) {
	(void)server;
	if (!win || !win->xdg_toplevel) {
		return false;
	}
	wlr_xdg_toplevel_send_close(win->xdg_toplevel);
	return true;
}

/* --- XDG Toplevel listeners --- */

static void handle_toplevel_commit(struct wl_listener *listener, void *data) {
	struct robot_window *win = wl_container_of(listener, win, commit);
	(void)data;

	win->commit_seq++;
	if (win->xdg_toplevel->base->initial_commit) {
		win->fullscreen = win->xdg_toplevel->requested.fullscreen;
		win->pinned_display_id = detect_pinned_display_id(win->xdg_toplevel);
		win->is_android = detect_is_android_window(win->xdg_toplevel);
		configure_window_geometry(win->server, win, true);
	} else if (win->mapped && win->is_android && win->server->splash.active &&
			win->xdg_toplevel->base->surface &&
			win->xdg_toplevel->base->surface->buffer != NULL) {
		robot_splash_hide(win->server);
	}
}

static void handle_toplevel_map(struct wl_listener *listener, void *data) {
	struct robot_window *win = wl_container_of(listener, win, map);
	struct robot_server *server = win->server;
	(void)data;

	win->mapped = true;
	win->fullscreen = win->xdg_toplevel->requested.fullscreen;
	win->pinned_display_id = detect_pinned_display_id(win->xdg_toplevel);
	win->is_android = detect_is_android_window(win->xdg_toplevel);

	if (win->xdg_toplevel->resource) {
		struct wl_client *client = wl_resource_get_client(win->xdg_toplevel->resource);
		if (client) {
			wl_client_get_credentials(client, &win->pid, NULL, NULL);
		}
	}

	wlr_log(WLR_INFO, "Mapped window id=%llu app_id='%s' title='%s' pid=%d android=%d pinned_display=%d",
		(unsigned long long)win->id,
		win->xdg_toplevel->app_id ? win->xdg_toplevel->app_id : "",
		win->xdg_toplevel->title ? win->xdg_toplevel->title : "",
		(int)win->pid, win->is_android, win->pinned_display_id);

	/*
	 * Do not steal focus if:
	 * 1) This window is pinned to a currently inactive DSI panel (e.g. waydroid.display.1
	 *    mapping at boot while DSI-2 is active), OR
	 * 2) A native Linux app is already focused on top of Waydroid.
	 */
	bool inactive_pinned = (win->pinned_display_id >= 0 &&
		server->active_output && server->active_output->display_id >= 0 &&
		win->pinned_display_id != server->active_output->display_id);
	bool linux_on_top = (win->is_android && server->focused_window &&
		server->focused_window != win && !server->focused_window->is_android);

	if (win->is_android && server->splash.active) {
		robot_splash_hide(server);
	}

	if (inactive_pinned || linux_on_top) {
		wlr_scene_node_set_enabled(&win->scene_tree->node, true);
		wlr_scene_node_lower_to_bottom(&win->scene_tree->node);
		configure_window_geometry(server, win, false);
		robot_ipc_broadcast_windows(server);
	} else {
		robot_window_focus(server, win);
	}
	robot_input_update_idle_inhibit(server);
}

static void handle_toplevel_unmap(struct wl_listener *listener, void *data) {
	struct robot_window *win = wl_container_of(listener, win, unmap);
	struct robot_server *server = win->server;
	(void)data;

	win->mapped = false;
	robot_input_clear_surface_touches(server, win->xdg_toplevel->base->surface);
	wlr_scene_node_set_enabled(&win->scene_tree->node, false);

	if (server->focused_window == win) {
		server->focused_window = NULL;
	}
	robot_wm_refocus_top(server);
	robot_input_update_idle_inhibit(server);
	robot_ipc_broadcast_windows(server);
}

static void handle_toplevel_destroy(struct wl_listener *listener, void *data) {
	struct robot_window *win = wl_container_of(listener, win, destroy);
	struct robot_server *server = win->server;
	(void)data;

	if (win->xdg_toplevel && win->xdg_toplevel->base && win->xdg_toplevel->base->surface) {
		robot_input_clear_surface_touches(server, win->xdg_toplevel->base->surface);
	}

	wl_list_remove(&win->map.link);
	wl_list_remove(&win->unmap.link);
	wl_list_remove(&win->commit.link);
	wl_list_remove(&win->destroy.link);
	wl_list_remove(&win->request_maximize.link);
	wl_list_remove(&win->request_fullscreen.link);
	wl_list_remove(&win->set_title.link);
	wl_list_remove(&win->set_app_id.link);
	wl_list_remove(&win->link);

	bool was_pinned = (win->pinned_display_id >= 0);
	if (server->focused_window == win) {
		server->focused_window = NULL;
	}
	free(win);
	if (was_pinned && !server->shutting_down) {
		robot_output_on_pinned_window_destroyed(server);
	}
	robot_wm_refocus_top(server);
	robot_ipc_broadcast_windows(server);
}

static void handle_toplevel_request_maximize(struct wl_listener *listener, void *data) {
	struct robot_window *win = wl_container_of(listener, win, request_maximize);
	(void)data;
	if (win->xdg_toplevel->base->initialized) {
		configure_window_geometry(win->server, win, true);
	}
}

static void handle_toplevel_request_fullscreen(struct wl_listener *listener, void *data) {
	struct robot_window *win = wl_container_of(listener, win, request_fullscreen);
	(void)data;
	win->fullscreen = win->xdg_toplevel->requested.fullscreen;
	if (win->xdg_toplevel->base->initialized) {
		configure_window_geometry(win->server, win, true);
	}
	robot_ipc_broadcast_windows(win->server);
}

static void handle_toplevel_set_title(struct wl_listener *listener, void *data) {
	struct robot_window *win = wl_container_of(listener, win, set_title);
	(void)data;
	win->is_android = detect_is_android_window(win->xdg_toplevel);
	if (win->mapped) {
		robot_ipc_broadcast_windows(win->server);
	}
}

static void handle_toplevel_set_app_id(struct wl_listener *listener, void *data) {
	struct robot_window *win = wl_container_of(listener, win, set_app_id);
	(void)data;
	int prev_pinned = win->pinned_display_id;
	win->pinned_display_id = detect_pinned_display_id(win->xdg_toplevel);
	win->is_android = detect_is_android_window(win->xdg_toplevel);
	if (win->pinned_display_id != prev_pinned && win->xdg_toplevel->base->initialized) {
		configure_window_geometry(win->server, win, true);
	}
	if (win->mapped) {
		robot_ipc_broadcast_windows(win->server);
	}
}

static void handle_new_xdg_toplevel(struct wl_listener *listener, void *data) {
	struct robot_server *server = wl_container_of(listener, server, new_xdg_toplevel);
	struct wlr_xdg_toplevel *toplevel = data;

	struct robot_window *win = calloc(1, sizeof(*win));
	if (!win) {
		return;
	}
	win->server = server;
	win->id = server->next_window_id++;
	win->xdg_toplevel = toplevel;
	win->pinned_display_id = detect_pinned_display_id(toplevel);
	win->is_android = detect_is_android_window(toplevel);
	win->scene_tree = wlr_scene_xdg_surface_create(server->layer_apps, toplevel->base);
	win->scene_tree->node.data = win;
	toplevel->base->data = win->scene_tree;
	wlr_scene_node_set_enabled(&win->scene_tree->node, false);

	wl_list_insert(&server->windows, &win->link);

	win->map.notify = handle_toplevel_map;
	wl_signal_add(&toplevel->base->surface->events.map, &win->map);
	win->unmap.notify = handle_toplevel_unmap;
	wl_signal_add(&toplevel->base->surface->events.unmap, &win->unmap);
	win->commit.notify = handle_toplevel_commit;
	wl_signal_add(&toplevel->base->surface->events.commit, &win->commit);
	win->destroy.notify = handle_toplevel_destroy;
	wl_signal_add(&toplevel->events.destroy, &win->destroy);

	win->request_maximize.notify = handle_toplevel_request_maximize;
	wl_signal_add(&toplevel->events.request_maximize, &win->request_maximize);
	win->request_fullscreen.notify = handle_toplevel_request_fullscreen;
	wl_signal_add(&toplevel->events.request_fullscreen, &win->request_fullscreen);
	win->set_title.notify = handle_toplevel_set_title;
	wl_signal_add(&toplevel->events.set_title, &win->set_title);
	win->set_app_id.notify = handle_toplevel_set_app_id;
	wl_signal_add(&toplevel->events.set_app_id, &win->set_app_id);
}

/* --- XDG Popup listeners --- */

static void handle_popup_commit(struct wl_listener *listener, void *data) {
	struct robot_xdg_popup *popup = wl_container_of(listener, popup, commit);
	(void)data;

	if (popup->xdg_popup->base->initial_commit && popup->server->active_output) {
		struct robot_output *out = popup->server->active_output;
		int lw = 0, lh = 0;
		robot_output_get_logical_size(out, &lw, &lh);
		int px = 0, py = 0;
		if (popup->scene_tree && popup->scene_tree->node.parent) {
			wlr_scene_node_coords(&popup->scene_tree->node.parent->node, &px, &py);
		}
		struct wlr_box constraint = {
			.x = out->layout_x - px,
			.y = out->layout_y - py,
			.width = lw,
			.height = lh,
		};
		wlr_xdg_popup_unconstrain_from_box(popup->xdg_popup, &constraint);
	}
}

static void handle_popup_destroy(struct wl_listener *listener, void *data) {
	struct robot_xdg_popup *popup = wl_container_of(listener, popup, destroy);
	(void)data;
	wl_list_remove(&popup->commit.link);
	wl_list_remove(&popup->destroy.link);
	free(popup);
}

static void handle_new_xdg_popup(struct wl_listener *listener, void *data) {
	struct robot_server *server = wl_container_of(listener, server, new_xdg_popup);
	struct wlr_xdg_popup *xdg_popup = data;

	struct wlr_scene_tree *parent_tree = server->layer_popups;
	if (xdg_popup->parent) {
		struct wlr_xdg_surface *parent_xdg =
			wlr_xdg_surface_try_from_wlr_surface(xdg_popup->parent);
		if (parent_xdg && parent_xdg->data) {
			parent_tree = parent_xdg->data;
		} else {
			struct wlr_layer_surface_v1 *parent_layer =
				wlr_layer_surface_v1_try_from_wlr_surface(xdg_popup->parent);
			if (parent_layer && parent_layer->data) {
				struct robot_layer_surface *rl = parent_layer->data;
				if (rl->scene_layer) {
					parent_tree = rl->scene_layer->tree;
				}
			}
		}
	}

	struct robot_xdg_popup *popup = calloc(1, sizeof(*popup));
	if (!popup) {
		return;
	}
	popup->server = server;
	popup->xdg_popup = xdg_popup;
	popup->scene_tree = wlr_scene_xdg_surface_create(parent_tree, xdg_popup->base);
	xdg_popup->base->data = popup->scene_tree;

	popup->commit.notify = handle_popup_commit;
	wl_signal_add(&xdg_popup->base->surface->events.commit, &popup->commit);
	popup->destroy.notify = handle_popup_destroy;
	wl_signal_add(&xdg_popup->events.destroy, &popup->destroy);
}

/* --- XDG Decoration (borderless mobile/full-bleed apps) & XDG Activation --- */

static void handle_deco_request_mode(struct wl_listener *listener, void *data) {
	struct robot_decoration *deco = wl_container_of(listener, deco, request_mode);
	(void)data;
	if (deco->wlr_deco->toplevel->base->initialized) {
		wlr_xdg_toplevel_decoration_v1_set_mode(
			deco->wlr_deco, WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
	}
}

static void handle_deco_destroy(struct wl_listener *listener, void *data) {
	struct robot_decoration *deco = wl_container_of(listener, deco, destroy);
	(void)data;
	wl_list_remove(&deco->request_mode.link);
	wl_list_remove(&deco->destroy.link);
	free(deco);
}

static void handle_new_toplevel_decoration(struct wl_listener *listener, void *data) {
	struct robot_server *server = wl_container_of(listener, server, new_toplevel_decoration);
	struct wlr_xdg_toplevel_decoration_v1 *wlr_deco = data;

	struct robot_decoration *deco = calloc(1, sizeof(*deco));
	if (!deco) {
		return;
	}
	deco->server = server;
	deco->wlr_deco = wlr_deco;

	deco->request_mode.notify = handle_deco_request_mode;
	wl_signal_add(&wlr_deco->events.request_mode, &deco->request_mode);
	deco->destroy.notify = handle_deco_destroy;
	wl_signal_add(&wlr_deco->events.destroy, &deco->destroy);

	if (wlr_deco->toplevel->base->initialized) {
		wlr_xdg_toplevel_decoration_v1_set_mode(
			wlr_deco, WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
	}
}

static void handle_xdg_activation_request(struct wl_listener *listener, void *data) {
	struct robot_server *server = wl_container_of(listener, server, xdg_activation_request);
	struct wlr_xdg_activation_v1_request_activate_event *ev = data;
	if (!ev || !ev->surface) {
		return;
	}
	struct robot_window *win = robot_window_from_surface(server, ev->surface);
	if (win && win->mapped) {
		robot_window_focus(server, win);
	}
}

void robot_xdg_init(struct robot_server *server) {
	server->xdg_shell = wlr_xdg_shell_create(server->wl_display, 6);
	server->new_xdg_toplevel.notify = handle_new_xdg_toplevel;
	wl_signal_add(&server->xdg_shell->events.new_toplevel, &server->new_xdg_toplevel);
	server->new_xdg_popup.notify = handle_new_xdg_popup;
	wl_signal_add(&server->xdg_shell->events.new_popup, &server->new_xdg_popup);

	server->xdg_deco_mgr = wlr_xdg_decoration_manager_v1_create(server->wl_display);
	server->new_toplevel_decoration.notify = handle_new_toplevel_decoration;
	wl_signal_add(&server->xdg_deco_mgr->events.new_toplevel_decoration,
		&server->new_toplevel_decoration);

	server->xdg_activation = wlr_xdg_activation_v1_create(server->wl_display);
	server->xdg_activation_request.notify = handle_xdg_activation_request;
	wl_signal_add(&server->xdg_activation->events.request_activate,
		&server->xdg_activation_request);
}

void robot_xdg_finish(struct robot_server *server) {
	wl_list_remove(&server->new_xdg_toplevel.link);
	wl_list_remove(&server->new_xdg_popup.link);
	wl_list_remove(&server->new_toplevel_decoration.link);
	wl_list_remove(&server->xdg_activation_request.link);
}
