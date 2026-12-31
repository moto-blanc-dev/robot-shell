#include "lwc.h"

#include <math.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wlr/util/edges.h>

/* ============================================================================
 * Window & Popup Lookups & Focus Management
 * ============================================================================ */

struct lwc_window *lwc_window_find_by_id(struct lwc_server *server, uint32_t win_id) {
	if (!server || win_id == 0) {
		return NULL;
	}
	struct lwc_window *win;
	wl_list_for_each(win, &server->windows, link) {
		if (win->id == win_id) {
			return win;
		}
	}
	return NULL;
}

struct wlr_surface *lwc_window_root_surface(const struct lwc_window *win) {
	if (!win) {
		return NULL;
	}
	if (!win->is_xwayland) {
		if (win->xdg_toplevel && win->xdg_toplevel->base) {
			return win->xdg_toplevel->base->surface;
		}
		return NULL;
	}
#ifdef HAVE_XWAYLAND
	if (win->xsurface) {
		return win->xsurface->surface;
	}
#endif
	return NULL;
}

struct wlr_surface *lwc_popup_root_surface(const struct lwc_popup *popup) {
	if (!popup) {
		return NULL;
	}
	if (!popup->is_xwayland) {
		if (popup->xdg_popup && popup->xdg_popup->base) {
			return popup->xdg_popup->base->surface;
		}
		return NULL;
	}
#ifdef HAVE_XWAYLAND
	if (popup->xsurface) {
		return popup->xsurface->surface;
	}
#endif
	return NULL;
}

struct lwc_window *lwc_window_from_surface(struct lwc_server *server,
		struct wlr_surface *surface) {
	if (!server || !surface) {
		return NULL;
	}
	struct wlr_surface *root = wlr_surface_get_root_surface(surface);

	/* Walk xdg_popup parent chain up to root toplevel */
	struct wlr_xdg_popup *xp = wlr_xdg_popup_try_from_wlr_surface(root);
	while (xp && xp->parent) {
		root = wlr_surface_get_root_surface(xp->parent);
		xp = wlr_xdg_popup_try_from_wlr_surface(root);
	}

	struct lwc_window *win;
	wl_list_for_each(win, &server->windows, link) {
		if (lwc_window_root_surface(win) == root) {
			return win;
		}
	}

	struct lwc_popup *popup;
	wl_list_for_each(popup, &server->popups, link) {
		if (lwc_popup_root_surface(popup) == root && popup->parent_win) {
			return popup->parent_win;
		}
	}
	return NULL;
}

struct lwc_popup *lwc_popup_find_by_id(struct lwc_server *server, uint32_t popup_id) {
	if (!server || popup_id == 0) {
		return NULL;
	}
	struct lwc_popup *popup;
	wl_list_for_each(popup, &server->popups, link) {
		if (popup->id == popup_id) {
			return popup;
		}
	}
	return NULL;
}

struct lwc_target *lwc_find_target(struct lwc_server *server,
		uint32_t win_id, uint32_t popup_id) {
	if (popup_id > 0) {
		struct lwc_popup *popup = lwc_popup_find_by_id(server, popup_id);
		return (popup && popup->detached) ? &popup->target : NULL;
	}
	struct lwc_window *win = lwc_window_find_by_id(server, win_id);
	return win ? &win->target : NULL;
}

void lwc_focus_surface(struct lwc_server *server, struct wlr_surface *surface,
		struct lwc_window *win) {
	struct wlr_surface *prev_surf = server->focused_surface;
	struct lwc_window *prev_win = server->focused_window;

	if (prev_surf == surface && prev_win == win) {
		return;
	}

	if (prev_win && prev_win != win) {
		prev_win->focused = false;
		if (!prev_win->is_xwayland && prev_win->xdg_toplevel) {
			wlr_xdg_toplevel_set_activated(prev_win->xdg_toplevel, false);
		} else if (prev_win->is_xwayland) {
			lwc_xwayland_activate_window(prev_win, false);
		}
	}

	server->focused_surface = surface;
	server->focused_window = win;

	if (!surface) {
		wlr_seat_keyboard_notify_clear_focus(server->seat);
		lwc_ime_on_focus_change(server, prev_surf, NULL);
		return;
	}

	if (win) {
		win->focused = true;
		if (!win->is_xwayland && win->xdg_toplevel) {
			wlr_xdg_toplevel_set_activated(win->xdg_toplevel, true);
		} else if (win->is_xwayland) {
			lwc_xwayland_raise_window(win);
			lwc_xwayland_activate_window(win, true);
		}
	}

	struct wlr_keyboard *kb = wlr_seat_get_keyboard(server->seat);
	if (kb) {
		wlr_seat_keyboard_notify_enter(server->seat, surface,
			kb->keycodes, kb->num_keycodes, &kb->modifiers);
	} else {
		wlr_seat_keyboard_notify_enter(server->seat, surface, NULL, 0, NULL);
	}

	lwc_ime_on_focus_change(server, prev_surf, surface);
}

void lwc_window_set_focus(struct lwc_server *server, struct lwc_window *win, bool focused) {
	if (!win) {
		if (!focused) {
			lwc_focus_surface(server, NULL, NULL);
		}
		return;
	}
	if (focused) {
		struct wlr_surface *surf = lwc_window_root_surface(win);
		if (surf && win->mapped) {
			lwc_focus_surface(server, surf, win);
		}
	} else {
		win->focused = false;
		if (!win->is_xwayland && win->xdg_toplevel) {
			wlr_xdg_toplevel_set_activated(win->xdg_toplevel, false);
		} else if (win->is_xwayland) {
			lwc_xwayland_activate_window(win, false);
		}
		if (server->focused_window == win) {
			lwc_focus_surface(server, NULL, NULL);
		}
	}
}

void lwc_window_configure(struct lwc_window *win, int phys_w, int phys_h,
		double scale, bool focused, bool suspended, bool freeform) {
	if (!win) {
		return;
	}
	struct lwc_server *server = win->server;

	if (scale < 0.5 || scale > 6.0) {
		scale = (server->last_scale >= 0.5 && server->last_scale <= 6.0)
			? server->last_scale
			: LINUX_WM_DEFAULT_SCALE;
	}
	server->last_scale = scale;
	if (phys_w <= 0) {
		phys_w = win->target.phys_w > 0 ? win->target.phys_w : 1080;
	}
	if (phys_h <= 0) {
		phys_h = win->target.phys_h > 0 ? win->target.phys_h : 2200;
	}

	int logical_w = (int)llround((double)phys_w / scale);
	int logical_h = (int)llround((double)phys_h / scale);
	if (logical_w < 1) logical_w = 1;
	if (logical_h < 1) logical_h = 1;

	if (!win->configured_by_android ||
			fabs(win->last_cfg_scale - scale) > 0.01 ||
			win->freeform != freeform) {
		wlr_log(WLR_INFO,
			"Configure win=%u (%s): phys=%dx%d logical=%dx%d scale=%.2f->%.2f freeform=%d",
			win->id, win->is_xwayland ? "x11" : "wl",
			phys_w, phys_h, logical_w, logical_h,
			win->last_cfg_scale, scale, freeform ? 1 : 0);
	}

	win->target.scale = scale;
	win->target.phys_w = phys_w;
	win->target.phys_h = phys_h;
	win->target.logical_w = logical_w;
	win->target.logical_h = logical_h;
	win->freeform = freeform;
	win->configured_by_android = true;

	lwc_target_set_suspended(&win->target, suspended);

	if (!win->is_xwayland && win->xdg_toplevel) {
		float out_scale = (float)ceil(scale);
		if (out_scale < 1.0f) out_scale = 1.0f;
		if (out_scale > 6.0f) out_scale = 6.0f;
		if (server->headless_output &&
				fabsf(server->headless_output->scale - out_scale) > 0.01f) {
			int out_dim = (int)llround(2560.0 * (double)out_scale);
			struct wlr_output_state out_state;
			wlr_output_state_init(&out_state);
			wlr_output_state_set_custom_mode(&out_state, out_dim, out_dim, 120000);
			wlr_output_state_set_scale(&out_state, out_scale);
			wlr_output_commit_state(server->headless_output, &out_state);
			wlr_output_state_finish(&out_state);
		}
		struct wlr_surface *surf = win->xdg_toplevel->base->surface;
		if (surf) {
			lwc_surface_notify_output_scale(server, surf, scale);
		}
		wlr_xdg_toplevel_set_suspended(win->xdg_toplevel, suspended);
		wlr_xdg_toplevel_set_activated(win->xdg_toplevel, focused);
		wlr_xdg_toplevel_set_fullscreen(win->xdg_toplevel, false);
		wlr_xdg_toplevel_set_maximized(win->xdg_toplevel, !freeform);
		/* Keep all four edges tiled even in Android freeform Desktop Windowing so
		 * GTK/Firefox/Electron CSD clients fill the Android SurfaceView edge-to-edge
		 * without drawing redundant drop-shadow margins inside Android's own frame. */
		wlr_xdg_toplevel_set_tiled(win->xdg_toplevel,
			WLR_EDGE_TOP | WLR_EDGE_BOTTOM | WLR_EDGE_LEFT | WLR_EDGE_RIGHT);
		wlr_xdg_toplevel_set_bounds(win->xdg_toplevel, logical_w, logical_h);
		wlr_xdg_toplevel_set_size(win->xdg_toplevel, logical_w, logical_h);

		win->last_cfg_w = logical_w;
		win->last_cfg_h = logical_h;
		win->last_cfg_scale = scale;
		win->last_cfg_focused = focused;
		win->last_cfg_suspended = suspended;
	} else if (win->is_xwayland) {
		lwc_xwayland_update_dpi(server, scale);
		lwc_xwayland_configure_window(win);
		win->last_cfg_w = phys_w;
		win->last_cfg_h = phys_h;
		win->last_cfg_scale = scale;
		win->last_cfg_focused = focused;
		win->last_cfg_suspended = suspended;
	}

	if (focused) {
		lwc_window_set_focus(server, win, true);
	} else if (server->focused_window == win) {
		lwc_window_set_focus(server, win, false);
	}

	/* Update scale on any detached popups belonging to this window */
	struct lwc_popup *popup;
	wl_list_for_each(popup, &server->popups, link) {
		if (popup->parent_win == win) {
			popup->target.scale = scale;
			struct wlr_surface *psurf = lwc_popup_root_surface(popup);
			if (psurf && !popup->is_xwayland) {
				lwc_surface_notify_output_scale(server, psurf, scale);
			}
		}
	}

	if (!suspended) {
		lwc_target_mark_dirty(&win->target);
	}
}

void lwc_window_close(struct lwc_window *win, bool force) {
	if (!win) {
		return;
	}
	if (!win->is_xwayland && win->xdg_toplevel) {
		wlr_xdg_toplevel_send_close(win->xdg_toplevel);
	} else if (win->is_xwayland) {
		lwc_xwayland_close_window(win);
	}
	if (force && win->pid > 0 && win->pid != getpid() && win->server) {
		bool shared_with_other_toplevel = false;
		struct lwc_window *other;
		wl_list_for_each(other, &win->server->windows, link) {
			if (other != win && other->mapped && other->pid == win->pid &&
					other->parent_win_id != win->id) {
				shared_with_other_toplevel = true;
				break;
			}
		}
		if (!shared_with_other_toplevel) {
			wlr_log(WLR_INFO, "Force-closing window id=%u via SIGTERM to pid=%d",
				win->id, (int)win->pid);
			kill(win->pid, SIGTERM);
		}
	}
}

void lwc_popup_dismiss(struct lwc_popup *popup) {
	if (!popup) {
		return;
	}
	if (!popup->is_xwayland && popup->xdg_popup) {
		wlr_xdg_popup_destroy(popup->xdg_popup);
	} else if (popup->is_xwayland) {
		lwc_xwayland_dismiss_popup(popup);
	}
}

void lwc_window_notify_mapped_all(struct lwc_server *server) {
	struct lwc_window *win;
	wl_list_for_each(win, &server->windows, link) {
		if (win->mapped) {
			win->announced = true;
			lwc_ipc_send_window_created(server, win);
		}
	}
	struct lwc_popup *popup;
	wl_list_for_each(popup, &server->popups, link) {
		if (popup->mapped && popup->detached && popup->id > 0) {
			popup->announced = true;
			lwc_ipc_send_popup_created(server, popup);
		}
	}
}

void lwc_window_teardown_all_swapchains(struct lwc_server *server) {
	struct lwc_window *win;
	wl_list_for_each(win, &server->windows, link) {
		lwc_target_teardown_swapchain(&win->target);
	}
	struct lwc_popup *popup;
	wl_list_for_each(popup, &server->popups, link) {
		lwc_target_teardown_swapchain(&popup->target);
	}
}

void lwc_window_detach_popups_of(struct lwc_server *server, struct lwc_window *win) {
	struct lwc_popup *popup;
	wl_list_for_each(popup, &server->popups, link) {
		if (popup->parent_win == win) {
			popup->parent_win = NULL;
		}
	}
}

/* ============================================================================
 * XDG Toplevel Listeners
 * ============================================================================ */

static struct lwc_window *find_window_by_xdg_toplevel(struct lwc_server *server,
		struct wlr_xdg_toplevel *tl) {
	if (!tl) {
		return NULL;
	}
	struct lwc_window *win;
	wl_list_for_each(win, &server->windows, link) {
		if (!win->is_xwayland && win->xdg_toplevel == tl) {
			return win;
		}
	}
	return NULL;
}

static void sync_xdg_toplevel_metadata(struct lwc_window *win, bool *changed_out) {
	struct wlr_xdg_toplevel *tl = win->xdg_toplevel;
	bool changed = false;

	const char *new_title = tl->title ? tl->title : "";
	if (!win->title || strcmp(win->title, new_title) != 0) {
		free(win->title);
		win->title = strdup(new_title);
		changed = true;
	}

	const char *new_app_id = tl->app_id ? tl->app_id : "";
	if (!win->app_id || strcmp(win->app_id, new_app_id) != 0) {
		free(win->app_id);
		win->app_id = strdup(new_app_id);
		changed = true;
	}

	if (win->min_w != tl->current.min_width || win->min_h != tl->current.min_height ||
			win->max_w != tl->current.max_width || win->max_h != tl->current.max_height) {
		win->min_w = tl->current.min_width;
		win->min_h = tl->current.min_height;
		win->max_w = tl->current.max_width;
		win->max_h = tl->current.max_height;
		changed = true;
	}

	struct lwc_window *parent = find_window_by_xdg_toplevel(win->server, tl->parent);
	win->parent_win_id = parent ? parent->id : 0;

	struct wlr_xdg_dialog_v1 *dlg = wlr_xdg_dialog_v1_try_from_wlr_xdg_toplevel(tl);
	win->is_modal = (dlg != NULL && dlg->modal);

	if (changed_out) {
		*changed_out = changed;
	}
}

static void handle_xdg_toplevel_commit(struct wl_listener *listener, void *data) {
	struct lwc_window *win = wl_container_of(listener, win, commit);
	struct wlr_xdg_toplevel *tl = win->xdg_toplevel;
	(void)data;

	if (tl->base->initial_commit) {
		lwc_surface_notify_output_scale(win->server, tl->base->surface, win->target.scale);
		/* Android's official Desktop Windowing App Header owns window controls. */
		wlr_xdg_toplevel_set_wm_capabilities(tl, 0);
		if (win->configured_by_android) {
			wlr_xdg_toplevel_set_size(tl, win->target.logical_w, win->target.logical_h);
		} else {
			wlr_xdg_toplevel_set_size(tl, 0, 0);
		}
		return;
	}

	if (win->mapped) {
		bool meta_changed = false;
		sync_xdg_toplevel_metadata(win, &meta_changed);
		if (meta_changed && win->announced) {
			lwc_ipc_send_window_updated(win->server, win, false);
		}
		lwc_target_mark_dirty(&win->target);
	}
}

static void handle_xdg_toplevel_map(struct wl_listener *listener, void *data) {
	struct lwc_window *win = wl_container_of(listener, win, map);
	struct lwc_server *server = win->server;
	struct wlr_xdg_toplevel *tl = win->xdg_toplevel;
	(void)data;

	win->mapped = true;
	wlr_scene_node_set_enabled(&win->target.scene_tree->node, true);

	if (tl->resource) {
		struct wl_client *client = wl_resource_get_client(tl->resource);
		if (client) {
			wl_client_get_credentials(client, &win->pid, NULL, NULL);
		}
	}

	sync_xdg_toplevel_metadata(win, NULL);

	struct wlr_box geo = tl->base->geometry;
	if (geo.width <= 0 || geo.height <= 0) {
		geo.width = tl->base->surface->current.width;
		geo.height = tl->base->surface->current.height;
	}
	win->init_w = geo.width > 0 ? geo.width : 540;
	win->init_h = geo.height > 0 ? geo.height : 1100;
	if (!win->configured_by_android) {
		win->target.logical_w = win->init_w;
		win->target.logical_h = win->init_h;
	}

	lwc_surface_notify_output_scale(server, tl->base->surface, win->target.scale);
	lwc_target_attach_surface(&win->target, tl->base->surface);

	wlr_log(WLR_INFO,
		"Mapped Wayland window id=%u app_id='%s' title='%s' pid=%d parent=%u modal=%d init=%dx%d",
		win->id,
		win->app_id ? win->app_id : "",
		win->title ? win->title : "",
		(int)win->pid, win->parent_win_id, win->is_modal ? 1 : 0,
		win->init_w, win->init_h);

	win->announced = true;
	lwc_ipc_send_window_created(server, win);
	lwc_target_mark_dirty(&win->target);
}

static void handle_xdg_toplevel_unmap(struct wl_listener *listener, void *data) {
	struct lwc_window *win = wl_container_of(listener, win, unmap);
	struct lwc_server *server = win->server;
	(void)data;

	win->mapped = false;
	lwc_input_clear_surface(server, win->xdg_toplevel->base->surface);
	if (server->focused_window == win) {
		lwc_focus_surface(server, NULL, NULL);
	}
	if (win->target.scene_tree) {
		wlr_scene_node_set_enabled(&win->target.scene_tree->node, false);
	}
	lwc_target_detach_surfaces(&win->target);
	lwc_target_teardown_swapchain(&win->target);

	if (win->announced) {
		win->announced = false;
		lwc_ipc_send_window_destroyed(server, win->id);
	}
}

static void handle_xdg_toplevel_destroy(struct wl_listener *listener, void *data) {
	struct lwc_window *win = wl_container_of(listener, win, destroy);
	struct lwc_server *server = win->server;
	(void)data;

	lwc_window_detach_popups_of(server, win);

	if (win->announced) {
		win->announced = false;
		lwc_ipc_send_window_destroyed(server, win->id);
	}
	if (server->focused_window == win) {
		lwc_focus_surface(server, NULL, NULL);
	}

	wl_list_remove(&win->map.link);
	wl_list_remove(&win->unmap.link);
	wl_list_remove(&win->commit.link);
	wl_list_remove(&win->destroy.link);
	wl_list_remove(&win->request_maximize.link);
	wl_list_remove(&win->request_fullscreen.link);
	wl_list_remove(&win->set_title.link);
	wl_list_remove(&win->set_app_id.link);
	wl_list_remove(&win->set_parent.link);
	if (win->xdg_dialog) {
		wl_list_remove(&win->dialog_set_modal.link);
		wl_list_remove(&win->dialog_destroy.link);
		win->xdg_dialog = NULL;
	}
	wl_list_remove(&win->link);

	lwc_target_finish(&win->target);
	free(win->app_id);
	free(win->title);
	free(win->icon_png_b64);
	free(win);
}

static void handle_xdg_toplevel_request_maximize(struct wl_listener *listener, void *data) {
	struct lwc_window *win = wl_container_of(listener, win, request_maximize);
	(void)data;
	if (win->xdg_toplevel->base->initialized) {
		wlr_xdg_surface_schedule_configure(win->xdg_toplevel->base);
	}
}

static void handle_xdg_toplevel_request_fullscreen(struct wl_listener *listener, void *data) {
	struct lwc_window *win = wl_container_of(listener, win, request_fullscreen);
	(void)data;
	if (win->xdg_toplevel->base->initialized) {
		wlr_xdg_surface_schedule_configure(win->xdg_toplevel->base);
	}
}

static void handle_xdg_toplevel_set_title(struct wl_listener *listener, void *data) {
	struct lwc_window *win = wl_container_of(listener, win, set_title);
	(void)data;
	bool changed = false;
	sync_xdg_toplevel_metadata(win, &changed);
	if (changed && win->announced) {
		lwc_ipc_send_window_updated(win->server, win, false);
	}
}

static void handle_xdg_toplevel_set_app_id(struct wl_listener *listener, void *data) {
	struct lwc_window *win = wl_container_of(listener, win, set_app_id);
	(void)data;
	bool changed = false;
	sync_xdg_toplevel_metadata(win, &changed);
	if (changed && win->announced) {
		lwc_ipc_send_window_updated(win->server, win, false);
	}
}

static void handle_xdg_toplevel_set_parent(struct wl_listener *listener, void *data) {
	struct lwc_window *win = wl_container_of(listener, win, set_parent);
	(void)data;
	sync_xdg_toplevel_metadata(win, NULL);
}

static void handle_new_xdg_toplevel(struct wl_listener *listener, void *data) {
	struct lwc_server *server = wl_container_of(listener, server, new_xdg_toplevel);
	struct wlr_xdg_toplevel *tl = data;

	struct lwc_window *win = calloc(1, sizeof(*win));
	if (!win) {
		return;
	}
	win->server = server;
	win->id = server->next_win_id++;
	win->is_xwayland = false;
	win->xdg_toplevel = tl;

	struct wlr_scene_tree *tree = wlr_scene_xdg_surface_create(server->windows_tree, tl->base);
	if (!tree) {
		free(win);
		return;
	}
	tree->node.data = win;
	tl->base->data = tree;
	wlr_scene_node_set_enabled(&tree->node, false);

	lwc_target_init(&win->target, server, win->id, 0, tree, false);
	wl_list_insert(&server->windows, &win->link);

	win->map.notify = handle_xdg_toplevel_map;
	wl_signal_add(&tl->base->surface->events.map, &win->map);
	win->unmap.notify = handle_xdg_toplevel_unmap;
	wl_signal_add(&tl->base->surface->events.unmap, &win->unmap);
	win->commit.notify = handle_xdg_toplevel_commit;
	wl_signal_add(&tl->base->surface->events.commit, &win->commit);
	win->destroy.notify = handle_xdg_toplevel_destroy;
	wl_signal_add(&tl->events.destroy, &win->destroy);
	win->request_maximize.notify = handle_xdg_toplevel_request_maximize;
	wl_signal_add(&tl->events.request_maximize, &win->request_maximize);
	win->request_fullscreen.notify = handle_xdg_toplevel_request_fullscreen;
	wl_signal_add(&tl->events.request_fullscreen, &win->request_fullscreen);
	win->set_title.notify = handle_xdg_toplevel_set_title;
	wl_signal_add(&tl->events.set_title, &win->set_title);
	win->set_app_id.notify = handle_xdg_toplevel_set_app_id;
	wl_signal_add(&tl->events.set_app_id, &win->set_app_id);
	win->set_parent.notify = handle_xdg_toplevel_set_parent;
	wl_signal_add(&tl->events.set_parent, &win->set_parent);
}

/* ============================================================================
 * XDG Popup Listeners (In-Bounds Compositing + Phase 3 Freeform Out-of-Bounds)
 * ============================================================================ */

static void xdg_popup_update_geometry(struct lwc_popup *popup, bool is_initial) {
	struct lwc_window *parent = popup->parent_win;
	struct wlr_xdg_popup *xp = popup->xdg_popup;
	if (!parent || !xp) {
		return;
	}

	int pw = parent->target.logical_w > 0 ? parent->target.logical_w : 540;
	int ph = parent->target.logical_h > 0 ? parent->target.logical_h : 1100;

	if (is_initial) {
		struct wlr_box constraint;
		if (parent->freeform) {
			/* Freeform mode: allow popups to extend outside parent window bounds */
			constraint = (struct wlr_box){
				.x = -1024,
				.y = -1024,
				.width = 4096,
				.height = 4096,
			};
		} else {
			/* Non-freeform mobile/split-screen: keep popups cleanly inside parent */
			constraint = (struct wlr_box){
				.x = 0,
				.y = 0,
				.width = pw,
				.height = ph,
			};
		}
		wlr_xdg_popup_unconstrain_from_box(xp, &constraint);
	}

	struct wlr_box geo = xp->scheduled.geometry;
	if (geo.width <= 0 || geo.height <= 0) {
		geo = xp->current.geometry;
	}
	int rel_x = 0, rel_y = 0;
	wlr_xdg_popup_get_toplevel_coords(xp, geo.x, geo.y, &rel_x, &rel_y);
	int w = geo.width > 0 ? geo.width : xp->base->surface->current.width;
	int h = geo.height > 0 ? geo.height : xp->base->surface->current.height;
	if (w < 1) w = 1;
	if (h < 1) h = 1;

	bool changed = (popup->rel_x != rel_x || popup->rel_y != rel_y ||
		popup->width != w || popup->height != h);
	popup->rel_x = rel_x;
	popup->rel_y = rel_y;
	popup->width = w;
	popup->height = h;

	bool oob = parent->freeform &&
		(rel_x < 0 || rel_y < 0 || rel_x + w > pw || rel_y + h > ph);

	if (oob && !popup->detached) {
		popup->detached = true;
		popup->id = popup->server->next_popup_id++;
		wlr_scene_node_reparent(&popup->scene_tree->node,
			popup->server->detached_popups_tree);
		wlr_scene_node_set_position(&popup->scene_tree->node, 0, 0);

		lwc_target_init(&popup->target, popup->server,
			popup->parent_win_id, popup->id, popup->scene_tree, false);
		popup->target.scale = parent->target.scale;
		popup->target.logical_w = w;
		popup->target.logical_h = h;
		lwc_target_attach_surface(&popup->target, xp->base->surface);

		if (popup->mapped && !popup->announced) {
			popup->announced = true;
			lwc_ipc_send_popup_created(popup->server, popup);
		}
	} else if (popup->detached && changed) {
		popup->target.logical_w = w;
		popup->target.logical_h = h;
		if (popup->announced) {
			lwc_ipc_send_popup_repositioned(popup->server, popup);
		}
	}
}

static void handle_xdg_popup_commit(struct wl_listener *listener, void *data) {
	struct lwc_popup *popup = wl_container_of(listener, popup, commit);
	(void)data;

	if (popup->xdg_popup->base->initial_commit) {
		double sc = popup->parent_win ? popup->parent_win->target.scale : LINUX_WM_DEFAULT_SCALE;
		lwc_surface_notify_output_scale(popup->server, popup->xdg_popup->base->surface, sc);
		xdg_popup_update_geometry(popup, true);
		return;
	}

	if (popup->mapped) {
		if (popup->detached) {
			lwc_target_mark_dirty(&popup->target);
		} else if (popup->parent_win) {
			lwc_target_mark_dirty(&popup->parent_win->target);
		}
	}
}

static void handle_xdg_popup_reposition(struct wl_listener *listener, void *data) {
	struct lwc_popup *popup = wl_container_of(listener, popup, reposition);
	(void)data;
	xdg_popup_update_geometry(popup, true);
}

static void handle_xdg_popup_map(struct wl_listener *listener, void *data) {
	struct lwc_popup *popup = wl_container_of(listener, popup, map);
	(void)data;

	popup->mapped = true;
	double sc = popup->parent_win ? popup->parent_win->target.scale : LINUX_WM_DEFAULT_SCALE;
	lwc_surface_notify_output_scale(popup->server, popup->xdg_popup->base->surface, sc);
	xdg_popup_update_geometry(popup, false);

	if (popup->detached) {
		if (!popup->announced) {
			popup->announced = true;
			lwc_ipc_send_popup_created(popup->server, popup);
		}
		lwc_target_mark_dirty(&popup->target);
	} else if (popup->parent_win) {
		lwc_target_attach_surface(&popup->parent_win->target, popup->xdg_popup->base->surface);
		lwc_target_mark_dirty(&popup->parent_win->target);
	}
}

static void handle_xdg_popup_unmap(struct wl_listener *listener, void *data) {
	struct lwc_popup *popup = wl_container_of(listener, popup, unmap);
	(void)data;

	popup->mapped = false;
	lwc_input_clear_surface(popup->server, popup->xdg_popup->base->surface);
	if (popup->detached) {
		lwc_target_detach_surfaces(&popup->target);
		lwc_target_teardown_swapchain(&popup->target);
		if (popup->announced) {
			popup->announced = false;
			lwc_ipc_send_popup_destroyed(popup->server, popup->id, popup->parent_win_id);
		}
	} else if (popup->parent_win) {
		lwc_target_mark_dirty(&popup->parent_win->target);
	}
}

static void handle_xdg_popup_destroy(struct wl_listener *listener, void *data) {
	struct lwc_popup *popup = wl_container_of(listener, popup, destroy);
	(void)data;

	if (popup->detached) {
		if (popup->announced) {
			popup->announced = false;
			lwc_ipc_send_popup_destroyed(popup->server, popup->id, popup->parent_win_id);
		}
		lwc_target_finish(&popup->target);
	} else if (popup->parent_win) {
		lwc_target_mark_dirty(&popup->parent_win->target);
	}

	wl_list_remove(&popup->map.link);
	wl_list_remove(&popup->unmap.link);
	wl_list_remove(&popup->commit.link);
	wl_list_remove(&popup->reposition.link);
	wl_list_remove(&popup->destroy.link);
	wl_list_remove(&popup->link);
	free(popup);
}

static void handle_new_xdg_popup(struct wl_listener *listener, void *data) {
	struct lwc_server *server = wl_container_of(listener, server, new_xdg_popup);
	struct wlr_xdg_popup *xp = data;

	struct lwc_window *parent_win = xp->parent
		? lwc_window_from_surface(server, xp->parent) : NULL;

	struct wlr_scene_tree *parent_tree = server->detached_popups_tree;
	if (xp->parent) {
		struct wlr_xdg_surface *parent_xdg =
			wlr_xdg_surface_try_from_wlr_surface(xp->parent);
		if (parent_xdg && parent_xdg->data) {
			parent_tree = parent_xdg->data;
		} else if (parent_win && parent_win->target.scene_tree) {
			parent_tree = parent_win->target.scene_tree;
		}
	}

	struct lwc_popup *popup = calloc(1, sizeof(*popup));
	if (!popup) {
		return;
	}
	popup->server = server;
	popup->parent_win = parent_win;
	popup->parent_win_id = parent_win ? parent_win->id : 0;
	popup->is_xwayland = false;
	popup->xdg_popup = xp;
	popup->scene_tree = wlr_scene_xdg_surface_create(parent_tree, xp->base);
	if (!popup->scene_tree) {
		free(popup);
		return;
	}
	xp->base->data = popup->scene_tree;
	wl_list_insert(&server->popups, &popup->link);

	popup->map.notify = handle_xdg_popup_map;
	wl_signal_add(&xp->base->surface->events.map, &popup->map);
	popup->unmap.notify = handle_xdg_popup_unmap;
	wl_signal_add(&xp->base->surface->events.unmap, &popup->unmap);
	popup->commit.notify = handle_xdg_popup_commit;
	wl_signal_add(&xp->base->surface->events.commit, &popup->commit);
	popup->reposition.notify = handle_xdg_popup_reposition;
	wl_signal_add(&xp->events.reposition, &popup->reposition);
	popup->destroy.notify = handle_xdg_popup_destroy;
	wl_signal_add(&xp->events.destroy, &popup->destroy);
}

/* ============================================================================
 * XDG Decoration (Borderless SSD), Activation, Dialog & Toplevel Icon
 * ============================================================================ */

struct lwc_decoration {
	struct wlr_xdg_toplevel_decoration_v1 *deco;
	struct wl_listener request_mode;
	struct wl_listener destroy;
};

static void handle_deco_request_mode(struct wl_listener *listener, void *data) {
	struct lwc_decoration *d = wl_container_of(listener, d, request_mode);
	(void)data;
	if (d->deco->toplevel->base->initialized) {
		wlr_xdg_toplevel_decoration_v1_set_mode(
			d->deco, WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
	}
}

static void handle_deco_destroy(struct wl_listener *listener, void *data) {
	struct lwc_decoration *d = wl_container_of(listener, d, destroy);
	(void)data;
	wl_list_remove(&d->request_mode.link);
	wl_list_remove(&d->destroy.link);
	free(d);
}

static void handle_new_toplevel_decoration(struct wl_listener *listener, void *data) {
	struct wlr_xdg_toplevel_decoration_v1 *wlr_deco = data;
	(void)listener;
	struct lwc_decoration *d = calloc(1, sizeof(*d));
	if (!d) {
		return;
	}
	d->deco = wlr_deco;
	d->request_mode.notify = handle_deco_request_mode;
	wl_signal_add(&wlr_deco->events.request_mode, &d->request_mode);
	d->destroy.notify = handle_deco_destroy;
	wl_signal_add(&wlr_deco->events.destroy, &d->destroy);

	if (wlr_deco->toplevel->base->initialized) {
		wlr_xdg_toplevel_decoration_v1_set_mode(
			wlr_deco, WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
	}
}

static void handle_xdg_activation_request(struct wl_listener *listener, void *data) {
	struct lwc_server *server = wl_container_of(listener, server, xdg_activation_request);
	struct wlr_xdg_activation_v1_request_activate_event *ev = data;
	if (!ev || !ev->surface) {
		return;
	}
	struct lwc_window *win = lwc_window_from_surface(server, ev->surface);
	if (win && win->mapped) {
		lwc_ipc_send_window_activate_request(server, win->id);
	}
}

static void handle_xdg_dialog_set_modal(struct wl_listener *listener, void *data) {
	struct lwc_window *win = wl_container_of(listener, win, dialog_set_modal);
	(void)data;
	if (win->xdg_dialog) {
		win->is_modal = win->xdg_dialog->modal;
	}
}

static void handle_xdg_dialog_destroy(struct wl_listener *listener, void *data) {
	struct lwc_window *win = wl_container_of(listener, win, dialog_destroy);
	(void)data;
	wl_list_remove(&win->dialog_set_modal.link);
	wl_list_remove(&win->dialog_destroy.link);
	win->xdg_dialog = NULL;
	win->is_modal = false;
}

static void handle_new_xdg_dialog(struct wl_listener *listener, void *data) {
	struct lwc_server *server = wl_container_of(listener, server, new_xdg_dialog);
	struct wlr_xdg_dialog_v1 *dlg = data;
	struct lwc_window *win = find_window_by_xdg_toplevel(server, dlg->xdg_toplevel);
	if (!win || win->xdg_dialog) {
		return;
	}
	win->xdg_dialog = dlg;
	win->is_modal = dlg->modal;
	win->dialog_set_modal.notify = handle_xdg_dialog_set_modal;
	wl_signal_add(&dlg->events.set_modal, &win->dialog_set_modal);
	win->dialog_destroy.notify = handle_xdg_dialog_destroy;
	wl_signal_add(&dlg->events.destroy, &win->dialog_destroy);
}

static void handle_xdg_set_icon(struct wl_listener *listener, void *data) {
	struct lwc_server *server = wl_container_of(listener, server, xdg_set_icon);
	struct wlr_xdg_toplevel_icon_manager_v1_set_icon_event *ev = data;
	if (!ev || !ev->toplevel) {
		return;
	}
	struct lwc_window *win = find_window_by_xdg_toplevel(server, ev->toplevel);
	if (!win) {
		return;
	}
	char *new_b64 = NULL;
	if (ev->icon) {
		struct wlr_xdg_toplevel_icon_v1_buffer *best = NULL;
		struct wlr_xdg_toplevel_icon_v1_buffer *ib;
		wl_list_for_each(ib, &ev->icon->buffers, link) {
			if (!ib->buffer) {
				continue;
			}
			if (!best) {
				best = ib;
			} else {
				int best_diff = abs(best->buffer->width - 128);
				int cur_diff = abs(ib->buffer->width - 128);
				if (cur_diff < best_diff) {
					best = ib;
				}
			}
		}
		if (best && best->buffer) {
			new_b64 = lwc_icon_from_wlr_buffer_b64(best->buffer);
		}
	}
	free(win->icon_png_b64);
	win->icon_png_b64 = new_b64;
	if (win->announced) {
		lwc_ipc_send_window_updated(server, win, true);
	}
}

void lwc_xdg_init(struct lwc_server *server) {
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

	server->xdg_dialog_mgr = wlr_xdg_wm_dialog_v1_create(server->wl_display, 1);
	server->new_xdg_dialog.notify = handle_new_xdg_dialog;
	wl_signal_add(&server->xdg_dialog_mgr->events.new_dialog, &server->new_xdg_dialog);

	server->xdg_icon_mgr = wlr_xdg_toplevel_icon_manager_v1_create(server->wl_display, 1);
	if (server->xdg_icon_mgr) {
		int icon_sizes[] = {128, 64, 48};
		wlr_xdg_toplevel_icon_manager_v1_set_sizes(server->xdg_icon_mgr, icon_sizes, 3);
		server->xdg_set_icon.notify = handle_xdg_set_icon;
		wl_signal_add(&server->xdg_icon_mgr->events.set_icon, &server->xdg_set_icon);
	}
}

void lwc_xdg_finish(struct lwc_server *server) {
	wl_list_remove(&server->new_xdg_toplevel.link);
	wl_list_remove(&server->new_xdg_popup.link);
	wl_list_remove(&server->new_toplevel_decoration.link);
	wl_list_remove(&server->xdg_activation_request.link);
	wl_list_remove(&server->new_xdg_dialog.link);
	if (server->xdg_icon_mgr) {
		wl_list_remove(&server->xdg_set_icon.link);
	}
}
