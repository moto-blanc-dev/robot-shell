#include "lwc.h"

#ifdef HAVE_XWAYLAND

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xcb/xcb.h>
#include <xcb/xcb_ewmh.h>
#include <xcb/xcb_icccm.h>

/* ============================================================================
 * Helpers: Xresources Xft.dpi, _NET_WM_ICON, Window Lookups
 * ============================================================================ */

const char *lwc_xwayland_display_name(const struct lwc_server *server) {
	if (!server || !server->xwayland || !server->xwayland->display_name) {
		return "";
	}
	return server->xwayland->display_name;
}

void lwc_xwayland_update_dpi(struct lwc_server *server, double scale) {
	if (!server || !server->xwayland) {
		return;
	}
	xcb_connection_t *conn = wlr_xwayland_get_xwm_connection(server->xwayland);
	if (!conn) {
		return;
	}
	if (scale < 0.5 || scale > 6.0) {
		scale = LINUX_WM_DEFAULT_SCALE;
	}
	int dpi = (int)llround(96.0 * scale);
	if (dpi < 72) dpi = 72;
	if (dpi > 480) dpi = 480;
	if (dpi == server->last_xft_dpi) {
		return;
	}
	server->last_xft_dpi = dpi;

	const xcb_setup_t *setup = xcb_get_setup(conn);
	if (!setup) {
		return;
	}
	xcb_screen_iterator_t iter = xcb_setup_roots_iterator(setup);
	if (!iter.data) {
		return;
	}

	char xres[256];
	int n = snprintf(xres, sizeof(xres),
		"Xft.dpi:\t%d\n"
		"Xft.antialias:\t1\n"
		"Xft.hinting:\t1\n"
		"Xft.rgba:\trgb\n",
		dpi);
	if (n <= 0 || (size_t)n >= sizeof(xres)) {
		return;
	}

	xcb_change_property(conn, XCB_PROP_MODE_REPLACE, iter.data->root,
		XCB_ATOM_RESOURCE_MANAGER, XCB_ATOM_STRING, 8, (uint32_t)n, xres);
	xcb_flush(conn);
	wlr_log(WLR_INFO, "Updated XWayland Xresources Xft.dpi=%d (scale=%.2f)", dpi, scale);
}

static struct lwc_window *find_xwayland_window(struct lwc_server *server,
		const struct wlr_xwayland_surface *xsurf) {
	if (!server || !xsurf) {
		return NULL;
	}
	struct lwc_window *win;
	wl_list_for_each(win, &server->windows, link) {
		if (win->is_xwayland && win->xsurface == xsurf) {
			return win;
		}
	}
	return NULL;
}

static struct lwc_window *find_parent_for_or_popup(struct lwc_server *server,
		const struct wlr_xwayland_surface *xsurf) {
	if (xsurf->parent) {
		struct lwc_window *p = find_xwayland_window(server, xsurf->parent);
		if (p) {
			return p;
		}
	}
	/* Match focused XWayland window of same PID first */
	if (xsurf->pid > 0 && server->focused_window &&
			server->focused_window->is_xwayland &&
			server->focused_window->mapped &&
			server->focused_window->pid == xsurf->pid) {
		return server->focused_window;
	}
	if (xsurf->pid > 0) {
		struct lwc_window *win;
		wl_list_for_each(win, &server->windows, link) {
			if (win->is_xwayland && win->mapped && win->pid == xsurf->pid) {
				return win;
			}
		}
	}
	if (server->focused_window && server->focused_window->is_xwayland &&
			server->focused_window->mapped) {
		return server->focused_window;
	}
	struct lwc_window *win;
	wl_list_for_each(win, &server->windows, link) {
		if (win->is_xwayland && win->mapped) {
			return win;
		}
	}
	return NULL;
}

static char *extract_xsurface_icon_b64(const struct wlr_xwayland_surface *xsurf) {
	xcb_ewmh_get_wm_icon_reply_t reply;
	if (!wlr_xwayland_surface_fetch_icon(xsurf, &reply)) {
		return NULL;
	}
	xcb_ewmh_wm_icon_iterator_t iter = xcb_ewmh_get_wm_icon_iterator(&reply);
	const uint32_t *best_data = NULL;
	uint32_t best_w = 0, best_h = 0;
	int best_score = 1 << 20;

	for (; iter.rem > 0; xcb_ewmh_get_wm_icon_next(&iter)) {
		if (iter.width == 0 || iter.height == 0 ||
				iter.width > 512 || iter.height > 512 || !iter.data) {
			continue;
		}
		int diff = abs((int)iter.width - 128);
		if (diff < best_score) {
			best_score = diff;
			best_w = iter.width;
			best_h = iter.height;
			best_data = iter.data;
		}
	}

	char *b64 = NULL;
	if (best_data && best_w > 0 && best_h > 0) {
		b64 = lwc_icon_encode_argb32_png_b64(best_data, best_w, best_h);
	}
	xcb_ewmh_get_wm_icon_reply_wipe(&reply);
	return b64;
}

static void sync_xwindow_metadata(struct lwc_window *win, bool *changed_out) {
	struct wlr_xwayland_surface *xs = win->xsurface;
	bool changed = false;

	const char *new_title = xs->title ? xs->title : "";
	if (!win->title || strcmp(win->title, new_title) != 0) {
		free(win->title);
		win->title = strdup(new_title);
		changed = true;
	}

	const char *cls = (xs->class && xs->class[0])
		? xs->class : (xs->instance ? xs->instance : "");
	if (!win->app_id || strcmp(win->app_id, cls) != 0) {
		free(win->app_id);
		win->app_id = strdup(cls);
		changed = true;
	}

	double sc = win->target.scale > 0.0 ? win->target.scale : LINUX_WM_DEFAULT_SCALE;
	int min_w = 0, min_h = 0, max_w = 0, max_h = 0;
	if (xs->size_hints) {
		if (xs->size_hints->min_width > 0) {
			min_w = (int)llround((double)xs->size_hints->min_width / sc);
		}
		if (xs->size_hints->min_height > 0) {
			min_h = (int)llround((double)xs->size_hints->min_height / sc);
		}
		if (xs->size_hints->max_width > 0) {
			max_w = (int)llround((double)xs->size_hints->max_width / sc);
		}
		if (xs->size_hints->max_height > 0) {
			max_h = (int)llround((double)xs->size_hints->max_height / sc);
		}
	}
	if (win->min_w != min_w || win->min_h != min_h ||
			win->max_w != max_w || win->max_h != max_h) {
		win->min_w = min_w;
		win->min_h = min_h;
		win->max_w = max_w;
		win->max_h = max_h;
		changed = true;
	}

	struct lwc_window *parent = find_xwayland_window(win->server, xs->parent);
	win->parent_win_id = parent ? parent->id : 0;
	win->is_modal = xs->modal;
	win->pid = xs->pid;

	if (changed_out) {
		*changed_out = changed;
	}
}

/* ============================================================================
 * Public XWayland Window Controls
 * ============================================================================ */

void lwc_xwayland_configure_window(struct lwc_window *win) {
	if (!win || !win->is_xwayland || !win->xsurface) {
		return;
	}
	int w = win->target.phys_w > 0 ? win->target.phys_w : 1080;
	int h = win->target.phys_h > 0 ? win->target.phys_h : 2200;
	if (w > 4096) w = 4096;
	if (h > 4096) h = 4096;

	wlr_xwayland_surface_set_minimized(win->xsurface, win->target.suspended);
	wlr_xwayland_surface_set_maximized(win->xsurface, !win->freeform, !win->freeform);
	wlr_xwayland_surface_set_fullscreen(win->xsurface, false);
	wlr_xwayland_surface_configure(win->xsurface, 0, 0, (uint16_t)w, (uint16_t)h);
}

void lwc_xwayland_activate_window(struct lwc_window *win, bool active) {
	if (!win || !win->is_xwayland || !win->xsurface) {
		return;
	}
	if (active) {
		enum wlr_xwayland_icccm_input_model model =
			wlr_xwayland_surface_icccm_input_model(win->xsurface);
		if (model == WLR_ICCCM_INPUT_MODEL_GLOBAL) {
			wlr_xwayland_surface_offer_focus(win->xsurface);
		}
	}
	wlr_xwayland_surface_activate(win->xsurface, active);
}

void lwc_xwayland_raise_window(struct lwc_window *win) {
	if (!win || !win->is_xwayland || !win->xsurface) {
		return;
	}
	wlr_xwayland_surface_restack(win->xsurface, NULL, XCB_STACK_MODE_ABOVE);
}

void lwc_xwayland_close_window(struct lwc_window *win) {
	if (!win || !win->is_xwayland || !win->xsurface) {
		return;
	}
	wlr_xwayland_surface_close(win->xsurface);
}

void lwc_xwayland_dismiss_popup(struct lwc_popup *popup) {
	if (!popup || !popup->is_xwayland || !popup->xsurface) {
		return;
	}
	wlr_xwayland_surface_close(popup->xsurface);
}

/* ============================================================================
 * Managed XWayland Window Lifecycle
 * ============================================================================ */

static void handle_xwin_commit(struct wl_listener *listener, void *data) {
	struct lwc_window *win = wl_container_of(listener, win, x_commit);
	(void)data;
	if (win->mapped) {
		lwc_target_mark_dirty(&win->target);
	}
}

static void handle_xwin_map(struct wl_listener *listener, void *data) {
	struct lwc_window *win = wl_container_of(listener, win, x_map);
	struct lwc_server *server = win->server;
	struct wlr_xwayland_surface *xs = win->xsurface;
	(void)data;

	if (!xs || !xs->surface) {
		return;
	}

	win->mapped = true;
	if (win->target.scene_tree) {
		wlr_scene_node_destroy(&win->target.scene_tree->node);
		win->target.scene_tree = NULL;
	}
	win->target.scene_tree = wlr_scene_subsurface_tree_create(
		server->windows_tree, xs->surface);
	if (win->target.scene_tree) {
		win->target.scene_tree->node.data = win;
		wlr_scene_node_set_position(&win->target.scene_tree->node, 0, 0);
		wlr_scene_node_set_enabled(&win->target.scene_tree->node, true);
	}

	sync_xwindow_metadata(win, NULL);

	free(win->icon_png_b64);
	win->icon_png_b64 = extract_xsurface_icon_b64(xs);

	double sc = win->target.scale > 0.0 ? win->target.scale : LINUX_WM_DEFAULT_SCALE;
	int w = xs->width > 0 ? xs->width : xs->surface->current.width;
	int h = xs->height > 0 ? xs->height : xs->surface->current.height;
	win->init_w = w > 0 ? (int)llround((double)w / sc) : 540;
	win->init_h = h > 0 ? (int)llround((double)h / sc) : 1100;
	if (!win->configured_by_android) {
		win->target.phys_w = w > 0 ? w : 1080;
		win->target.phys_h = h > 0 ? h : 2200;
		win->target.logical_w = win->init_w;
		win->target.logical_h = win->init_h;
		wlr_xwayland_surface_configure(xs, 0, 0,
			(uint16_t)win->target.phys_w, (uint16_t)win->target.phys_h);
	} else {
		lwc_xwayland_configure_window(win);
	}

	lwc_target_attach_surface(&win->target, xs->surface);
	if (server->headless_output) {
		wlr_surface_send_enter(xs->surface, server->headless_output);
	}

	wlr_log(WLR_INFO,
		"Mapped XWayland window id=%u class='%s' title='%s' pid=%d parent=%u modal=%d x11=%dx%d",
		win->id,
		win->app_id ? win->app_id : "",
		win->title ? win->title : "",
		(int)win->pid, win->parent_win_id, win->is_modal ? 1 : 0,
		(int)xs->width, (int)xs->height);

	win->announced = true;
	lwc_ipc_send_window_created(server, win);
	lwc_target_mark_dirty(&win->target);
}

static void handle_xwin_unmap(struct wl_listener *listener, void *data) {
	struct lwc_window *win = wl_container_of(listener, win, x_unmap);
	struct lwc_server *server = win->server;
	(void)data;

	win->mapped = false;
	if (win->xsurface && win->xsurface->surface) {
		lwc_input_clear_surface(server, win->xsurface->surface);
	}
	if (server->focused_window == win) {
		lwc_focus_surface(server, NULL, NULL);
	}
	lwc_target_detach_surfaces(&win->target);
	lwc_target_teardown_swapchain(&win->target);
	if (win->target.scene_tree) {
		wlr_scene_node_destroy(&win->target.scene_tree->node);
		win->target.scene_tree = NULL;
	}
	if (win->announced) {
		win->announced = false;
		lwc_ipc_send_window_destroyed(server, win->id);
	}
}

static void handle_xwin_associate(struct wl_listener *listener, void *data) {
	struct lwc_window *win = wl_container_of(listener, win, x_associate);
	(void)data;
	if (!win->xsurface || !win->xsurface->surface || win->x_associated) {
		return;
	}
	win->x_associated = true;
	win->x_map.notify = handle_xwin_map;
	wl_signal_add(&win->xsurface->surface->events.map, &win->x_map);
	win->x_unmap.notify = handle_xwin_unmap;
	wl_signal_add(&win->xsurface->surface->events.unmap, &win->x_unmap);
	win->x_commit.notify = handle_xwin_commit;
	wl_signal_add(&win->xsurface->surface->events.commit, &win->x_commit);
	if (win->xsurface->surface->mapped) {
		handle_xwin_map(&win->x_map, NULL);
	}
}

static void handle_xwin_dissociate(struct wl_listener *listener, void *data) {
	struct lwc_window *win = wl_container_of(listener, win, x_dissociate);
	(void)data;
	if (!win->x_associated) {
		return;
	}
	win->x_associated = false;
	wl_list_remove(&win->x_map.link);
	wl_list_remove(&win->x_unmap.link);
	wl_list_remove(&win->x_commit.link);
}

static void handle_xwin_request_configure(struct wl_listener *listener, void *data) {
	struct lwc_window *win = wl_container_of(listener, win, x_request_configure);
	struct wlr_xwayland_surface_configure_event *ev = data;
	if (win->configured_by_android) {
		lwc_xwayland_configure_window(win);
	} else {
		uint16_t w = ev->width > 0 ? ev->width : 1080;
		uint16_t h = ev->height > 0 ? ev->height : 2200;
		wlr_xwayland_surface_configure(win->xsurface, 0, 0, w, h);
	}
}

static void handle_xwin_request_activate(struct wl_listener *listener, void *data) {
	struct lwc_window *win = wl_container_of(listener, win, x_request_activate);
	(void)data;
	if (win->mapped) {
		lwc_ipc_send_window_activate_request(win->server, win->id);
	}
}

static void handle_xwin_request_maximize(struct wl_listener *listener, void *data) {
	struct lwc_window *win = wl_container_of(listener, win, x_request_maximize);
	(void)data;
	if (win->configured_by_android) {
		lwc_xwayland_configure_window(win);
	}
}

static void handle_xwin_request_fullscreen(struct wl_listener *listener, void *data) {
	struct lwc_window *win = wl_container_of(listener, win, x_request_fullscreen);
	(void)data;
	if (win->configured_by_android) {
		lwc_xwayland_configure_window(win);
	}
}

static void handle_xwin_set_title(struct wl_listener *listener, void *data) {
	struct lwc_window *win = wl_container_of(listener, win, x_set_title);
	(void)data;
	bool changed = false;
	sync_xwindow_metadata(win, &changed);
	if (changed && win->announced) {
		lwc_ipc_send_window_updated(win->server, win, false);
	}
}

static void handle_xwin_set_class(struct wl_listener *listener, void *data) {
	struct lwc_window *win = wl_container_of(listener, win, x_set_class);
	(void)data;
	bool changed = false;
	sync_xwindow_metadata(win, &changed);
	if (changed && win->announced) {
		lwc_ipc_send_window_updated(win->server, win, false);
	}
}

static void handle_xwin_set_parent(struct wl_listener *listener, void *data) {
	struct lwc_window *win = wl_container_of(listener, win, x_set_parent);
	(void)data;
	sync_xwindow_metadata(win, NULL);
}

static void handle_xwin_set_hints(struct wl_listener *listener, void *data) {
	struct lwc_window *win = wl_container_of(listener, win, x_set_hints);
	(void)data;
	sync_xwindow_metadata(win, NULL);
}

static void handle_xwin_set_size_hints(struct wl_listener *listener, void *data) {
	struct lwc_window *win = wl_container_of(listener, win, x_set_size_hints);
	(void)data;
	bool changed = false;
	sync_xwindow_metadata(win, &changed);
	if (changed && win->announced) {
		lwc_ipc_send_window_updated(win->server, win, false);
	}
}

static void handle_xwin_set_icon(struct wl_listener *listener, void *data) {
	struct lwc_window *win = wl_container_of(listener, win, x_set_icon);
	(void)data;
	char *b64 = extract_xsurface_icon_b64(win->xsurface);
	free(win->icon_png_b64);
	win->icon_png_b64 = b64;
	if (win->announced) {
		lwc_ipc_send_window_updated(win->server, win, true);
	}
}

static void handle_xwin_map_request(struct wl_listener *listener, void *data) {
	struct lwc_window *win = wl_container_of(listener, win, x_map_request);
	(void)data;
	if (win->configured_by_android) {
		lwc_xwayland_configure_window(win);
	}
}

static void handle_xwin_destroy(struct wl_listener *listener, void *data) {
	struct lwc_window *win = wl_container_of(listener, win, x_destroy);
	struct lwc_server *server = win->server;
	(void)data;

	lwc_window_detach_popups_of(server, win);

	if (win->x_associated) {
		win->x_associated = false;
		wl_list_remove(&win->x_map.link);
		wl_list_remove(&win->x_unmap.link);
		wl_list_remove(&win->x_commit.link);
	}
	if (win->announced) {
		win->announced = false;
		lwc_ipc_send_window_destroyed(server, win->id);
	}
	if (server->focused_window == win) {
		lwc_focus_surface(server, NULL, NULL);
	}

	wl_list_remove(&win->x_associate.link);
	wl_list_remove(&win->x_dissociate.link);
	wl_list_remove(&win->x_request_configure.link);
	wl_list_remove(&win->x_request_activate.link);
	wl_list_remove(&win->x_request_maximize.link);
	wl_list_remove(&win->x_request_fullscreen.link);
	wl_list_remove(&win->x_set_title.link);
	wl_list_remove(&win->x_set_class.link);
	wl_list_remove(&win->x_set_parent.link);
	wl_list_remove(&win->x_set_hints.link);
	wl_list_remove(&win->x_set_size_hints.link);
	wl_list_remove(&win->x_set_icon.link);
	wl_list_remove(&win->x_map_request.link);
	wl_list_remove(&win->x_destroy.link);
	wl_list_remove(&win->link);

	if (win->target.scene_tree) {
		wlr_scene_node_destroy(&win->target.scene_tree->node);
		win->target.scene_tree = NULL;
	}
	lwc_target_finish(&win->target);
	free(win->app_id);
	free(win->title);
	free(win->icon_png_b64);
	free(win);
}

/* ============================================================================
 * XWayland Override-Redirect Popups (In-Bounds + Phase 3 Freeform Out-of-Bounds)
 * ============================================================================ */

static void xpopup_sync_placement(struct lwc_popup *popup) {
	struct wlr_xwayland_surface *xs = popup->xsurface;
	struct lwc_window *parent = popup->parent_win;
	if (!xs || !parent || !parent->xsurface) {
		return;
	}

	double sc = parent->target.scale > 0.0 ? parent->target.scale : LINUX_WM_DEFAULT_SCALE;
	int px = (int)xs->x - (int)parent->xsurface->x;
	int py = (int)xs->y - (int)parent->xsurface->y;
	int pw_phys = xs->width > 0 ? xs->width : 1;
	int ph_phys = xs->height > 0 ? xs->height : 1;

	int rel_x = (int)llround((double)px / sc);
	int rel_y = (int)llround((double)py / sc);
	int w = (int)llround((double)pw_phys / sc);
	int h = (int)llround((double)ph_phys / sc);
	if (w < 1) w = 1;
	if (h < 1) h = 1;

	int parent_lw = parent->target.logical_w > 0 ? parent->target.logical_w : 540;
	int parent_lh = parent->target.logical_h > 0 ? parent->target.logical_h : 1100;

	bool changed = (popup->rel_x != rel_x || popup->rel_y != rel_y ||
		popup->width != w || popup->height != h);
	popup->rel_x = rel_x;
	popup->rel_y = rel_y;
	popup->width = w;
	popup->height = h;

	bool oob = parent->freeform &&
		(rel_x < 0 || rel_y < 0 || rel_x + w > parent_lw || rel_y + h > parent_lh);

	if (oob && !popup->detached) {
		popup->detached = true;
		popup->id = popup->server->next_popup_id++;
		if (popup->scene_tree) {
			wlr_scene_node_reparent(&popup->scene_tree->node,
				popup->server->detached_popups_tree);
			wlr_scene_node_set_position(&popup->scene_tree->node, 0, 0);
		}
		lwc_target_init(&popup->target, popup->server,
			popup->parent_win_id, popup->id, popup->scene_tree, true);
		popup->target.scale = sc;
		popup->target.phys_w = pw_phys;
		popup->target.phys_h = ph_phys;
		popup->target.logical_w = w;
		popup->target.logical_h = h;
		if (xs->surface) {
			lwc_target_attach_surface(&popup->target, xs->surface);
		}
		if (popup->mapped && !popup->announced) {
			popup->announced = true;
			lwc_ipc_send_popup_created(popup->server, popup);
		}
	} else if (popup->detached) {
		popup->target.phys_w = pw_phys;
		popup->target.phys_h = ph_phys;
		popup->target.logical_w = w;
		popup->target.logical_h = h;
		if (changed && popup->announced) {
			lwc_ipc_send_popup_repositioned(popup->server, popup);
		}
	} else if (popup->scene_tree) {
		/* Non-freeform or in-bounds: clamp cleanly within parent physical bounds */
		int max_x = parent->target.phys_w - pw_phys;
		int max_y = parent->target.phys_h - ph_phys;
		if (max_x < 0) max_x = 0;
		if (max_y < 0) max_y = 0;
		int cx = px < 0 ? 0 : (px > max_x ? max_x : px);
		int cy = py < 0 ? 0 : (py > max_y ? max_y : py);
		wlr_scene_node_set_position(&popup->scene_tree->node, cx, cy);
	}
}

static void handle_xpopup_commit(struct wl_listener *listener, void *data) {
	struct lwc_popup *popup = wl_container_of(listener, popup, x_commit);
	(void)data;
	if (!popup->mapped) {
		return;
	}
	if (popup->detached) {
		lwc_target_mark_dirty(&popup->target);
	} else if (popup->parent_win) {
		lwc_target_mark_dirty(&popup->parent_win->target);
	}
}

static void handle_xpopup_map(struct wl_listener *listener, void *data) {
	struct lwc_popup *popup = wl_container_of(listener, popup, x_map);
	struct wlr_xwayland_surface *xs = popup->xsurface;
	(void)data;
	if (!xs || !xs->surface) {
		return;
	}

	popup->parent_win = find_parent_for_or_popup(popup->server, xs);
	popup->parent_win_id = popup->parent_win ? popup->parent_win->id : 0;

	struct wlr_scene_tree *parent_tree =
		(popup->parent_win && popup->parent_win->target.scene_tree)
			? popup->parent_win->target.scene_tree
			: popup->server->detached_popups_tree;

	if (popup->scene_tree) {
		wlr_scene_node_destroy(&popup->scene_tree->node);
	}
	popup->scene_tree = wlr_scene_subsurface_tree_create(parent_tree, xs->surface);
	popup->mapped = true;

	xpopup_sync_placement(popup);

	if (popup->detached) {
		if (!popup->announced) {
			popup->announced = true;
			lwc_ipc_send_popup_created(popup->server, popup);
		}
		lwc_target_mark_dirty(&popup->target);
	} else if (popup->parent_win) {
		lwc_target_attach_surface(&popup->parent_win->target, xs->surface);
		lwc_target_mark_dirty(&popup->parent_win->target);
	}

	if (wlr_xwayland_surface_override_redirect_wants_focus(xs)) {
		wlr_seat_keyboard_notify_enter(popup->server->seat, xs->surface,
			popup->server->keyboard.keycodes,
			popup->server->keyboard.num_keycodes,
			&popup->server->keyboard.modifiers);
	}
}

static void handle_xpopup_unmap(struct wl_listener *listener, void *data) {
	struct lwc_popup *popup = wl_container_of(listener, popup, x_unmap);
	struct lwc_server *server = popup->server;
	(void)data;

	popup->mapped = false;
	if (popup->xsurface && popup->xsurface->surface) {
		bool had_kb = (server->seat->keyboard_state.focused_surface ==
			popup->xsurface->surface);
		lwc_input_clear_surface(server, popup->xsurface->surface);
		if (had_kb && popup->parent_win && popup->parent_win->mapped &&
				popup->parent_win->focused) {
			struct wlr_surface *psurf = lwc_window_root_surface(popup->parent_win);
			if (psurf) {
				wlr_seat_keyboard_notify_enter(server->seat, psurf,
					server->keyboard.keycodes,
					server->keyboard.num_keycodes,
					&server->keyboard.modifiers);
			}
		}
	}
	if (popup->detached) {
		if (popup->announced) {
			popup->announced = false;
			lwc_ipc_send_popup_destroyed(server, popup->id, popup->parent_win_id);
		}
		lwc_target_finish(&popup->target);
		popup->detached = false;
		popup->id = 0;
	} else if (popup->parent_win) {
		lwc_target_mark_dirty(&popup->parent_win->target);
	}
	if (popup->scene_tree) {
		wlr_scene_node_destroy(&popup->scene_tree->node);
		popup->scene_tree = NULL;
		popup->target.scene_tree = NULL;
	}
}

static void handle_xpopup_associate(struct wl_listener *listener, void *data) {
	struct lwc_popup *popup = wl_container_of(listener, popup, x_associate);
	(void)data;
	if (!popup->xsurface || !popup->xsurface->surface || popup->x_associated) {
		return;
	}
	popup->x_associated = true;
	popup->x_map.notify = handle_xpopup_map;
	wl_signal_add(&popup->xsurface->surface->events.map, &popup->x_map);
	popup->x_unmap.notify = handle_xpopup_unmap;
	wl_signal_add(&popup->xsurface->surface->events.unmap, &popup->x_unmap);
	popup->x_commit.notify = handle_xpopup_commit;
	wl_signal_add(&popup->xsurface->surface->events.commit, &popup->x_commit);
	if (popup->xsurface->surface->mapped) {
		handle_xpopup_map(&popup->x_map, NULL);
	}
}

static void handle_xpopup_dissociate(struct wl_listener *listener, void *data) {
	struct lwc_popup *popup = wl_container_of(listener, popup, x_dissociate);
	(void)data;
	if (!popup->x_associated) {
		return;
	}
	popup->x_associated = false;
	wl_list_remove(&popup->x_map.link);
	wl_list_remove(&popup->x_unmap.link);
	wl_list_remove(&popup->x_commit.link);
}

static void handle_xpopup_request_configure(struct wl_listener *listener, void *data) {
	struct lwc_popup *popup = wl_container_of(listener, popup, x_request_configure);
	struct wlr_xwayland_surface_configure_event *ev = data;
	wlr_xwayland_surface_configure(popup->xsurface, ev->x, ev->y, ev->width, ev->height);
	if (popup->mapped) {
		xpopup_sync_placement(popup);
	}
}

static void handle_xpopup_set_geometry(struct wl_listener *listener, void *data) {
	struct lwc_popup *popup = wl_container_of(listener, popup, x_set_geometry);
	(void)data;
	if (popup->mapped) {
		xpopup_sync_placement(popup);
	}
}

static void handle_xpopup_destroy(struct wl_listener *listener, void *data) {
	struct lwc_popup *popup = wl_container_of(listener, popup, x_destroy);
	(void)data;

	if (popup->x_associated) {
		popup->x_associated = false;
		wl_list_remove(&popup->x_map.link);
		wl_list_remove(&popup->x_unmap.link);
		wl_list_remove(&popup->x_commit.link);
	}
	if (popup->detached) {
		if (popup->announced) {
			popup->announced = false;
			lwc_ipc_send_popup_destroyed(popup->server, popup->id, popup->parent_win_id);
		}
		lwc_target_finish(&popup->target);
	} else if (popup->parent_win) {
		lwc_target_mark_dirty(&popup->parent_win->target);
	}
	if (popup->scene_tree) {
		wlr_scene_node_destroy(&popup->scene_tree->node);
		popup->scene_tree = NULL;
	}

	wl_list_remove(&popup->x_associate.link);
	wl_list_remove(&popup->x_dissociate.link);
	wl_list_remove(&popup->x_request_configure.link);
	wl_list_remove(&popup->x_set_geometry.link);
	wl_list_remove(&popup->x_destroy.link);
	wl_list_remove(&popup->link);
	free(popup);
}

/* ============================================================================
 * XWayland Server Events
 * ============================================================================ */

static void handle_xwayland_ready(struct wl_listener *listener, void *data) {
	struct lwc_server *server = wl_container_of(listener, server, xwayland_ready);
	(void)data;
	wlr_xwayland_set_seat(server->xwayland, server->seat);
	struct wlr_box workarea = {0, 0, 2560, 2560};
	wlr_xwayland_set_workareas(server->xwayland, &workarea, 1);
	server->last_xft_dpi = 0;
	lwc_xwayland_update_dpi(server,
		(server->last_scale >= 0.5 && server->last_scale <= 6.0)
			? server->last_scale
			: LINUX_WM_DEFAULT_SCALE);
	wlr_log(WLR_INFO, "XWayland ready on DISPLAY=%s", lwc_xwayland_display_name(server));
}

static void handle_new_xwayland_surface(struct wl_listener *listener, void *data) {
	struct lwc_server *server = wl_container_of(listener, server, new_xwayland_surface);
	struct wlr_xwayland_surface *xs = data;

	if (xs->override_redirect) {
		struct lwc_popup *popup = calloc(1, sizeof(*popup));
		if (!popup) {
			return;
		}
		popup->server = server;
		popup->is_xwayland = true;
		popup->xsurface = xs;
		wl_list_insert(&server->popups, &popup->link);

		popup->x_associate.notify = handle_xpopup_associate;
		wl_signal_add(&xs->events.associate, &popup->x_associate);
		popup->x_dissociate.notify = handle_xpopup_dissociate;
		wl_signal_add(&xs->events.dissociate, &popup->x_dissociate);
		popup->x_request_configure.notify = handle_xpopup_request_configure;
		wl_signal_add(&xs->events.request_configure, &popup->x_request_configure);
		popup->x_set_geometry.notify = handle_xpopup_set_geometry;
		wl_signal_add(&xs->events.set_geometry, &popup->x_set_geometry);
		popup->x_destroy.notify = handle_xpopup_destroy;
		wl_signal_add(&xs->events.destroy, &popup->x_destroy);

		if (xs->surface) {
			handle_xpopup_associate(&popup->x_associate, NULL);
		}
		return;
	}

	struct lwc_window *win = calloc(1, sizeof(*win));
	if (!win) {
		return;
	}
	win->server = server;
	win->id = server->next_win_id++;
	win->is_xwayland = true;
	win->xsurface = xs;
	lwc_target_init(&win->target, server, win->id, 0, NULL, true);
	wl_list_insert(&server->windows, &win->link);

	win->x_associate.notify = handle_xwin_associate;
	wl_signal_add(&xs->events.associate, &win->x_associate);
	win->x_dissociate.notify = handle_xwin_dissociate;
	wl_signal_add(&xs->events.dissociate, &win->x_dissociate);
	win->x_request_configure.notify = handle_xwin_request_configure;
	wl_signal_add(&xs->events.request_configure, &win->x_request_configure);
	win->x_request_activate.notify = handle_xwin_request_activate;
	wl_signal_add(&xs->events.request_activate, &win->x_request_activate);
	win->x_request_maximize.notify = handle_xwin_request_maximize;
	wl_signal_add(&xs->events.request_maximize, &win->x_request_maximize);
	win->x_request_fullscreen.notify = handle_xwin_request_fullscreen;
	wl_signal_add(&xs->events.request_fullscreen, &win->x_request_fullscreen);
	win->x_set_title.notify = handle_xwin_set_title;
	wl_signal_add(&xs->events.set_title, &win->x_set_title);
	win->x_set_class.notify = handle_xwin_set_class;
	wl_signal_add(&xs->events.set_class, &win->x_set_class);
	win->x_set_parent.notify = handle_xwin_set_parent;
	wl_signal_add(&xs->events.set_parent, &win->x_set_parent);
	win->x_set_hints.notify = handle_xwin_set_hints;
	wl_signal_add(&xs->events.set_hints, &win->x_set_hints);
	win->x_set_size_hints.notify = handle_xwin_set_size_hints;
	wl_signal_add(&xs->events.set_size_hints, &win->x_set_size_hints);
	win->x_set_icon.notify = handle_xwin_set_icon;
	wl_signal_add(&xs->events.set_icon, &win->x_set_icon);
	win->x_map_request.notify = handle_xwin_map_request;
	wl_signal_add(&xs->events.map_request, &win->x_map_request);
	win->x_destroy.notify = handle_xwin_destroy;
	wl_signal_add(&xs->events.destroy, &win->x_destroy);

	if (xs->surface) {
		handle_xwin_associate(&win->x_associate, NULL);
	}
}

void lwc_xwayland_init(struct lwc_server *server) {
	if (!server->enable_xwayland) {
		return;
	}
	server->xwayland = wlr_xwayland_create(server->wl_display, server->compositor, true);
	if (!server->xwayland) {
		wlr_log(WLR_ERROR, "Failed to create lazy XWayland server");
		return;
	}
	server->xwayland_ready.notify = handle_xwayland_ready;
	wl_signal_add(&server->xwayland->events.ready, &server->xwayland_ready);
	server->new_xwayland_surface.notify = handle_new_xwayland_surface;
	wl_signal_add(&server->xwayland->events.new_surface, &server->new_xwayland_surface);
}

void lwc_xwayland_finish(struct lwc_server *server) {
	if (server->xwayland) {
		wl_list_remove(&server->xwayland_ready.link);
		wl_list_remove(&server->new_xwayland_surface.link);
		wlr_xwayland_destroy(server->xwayland);
		server->xwayland = NULL;
	}
}

#else

const char *lwc_xwayland_display_name(const struct lwc_server *server) {
	(void)server;
	return "";
}
void lwc_xwayland_update_dpi(struct lwc_server *server, double scale) {
	(void)server; (void)scale;
}
void lwc_xwayland_configure_window(struct lwc_window *win) { (void)win; }
void lwc_xwayland_activate_window(struct lwc_window *win, bool active) {
	(void)win; (void)active;
}
void lwc_xwayland_raise_window(struct lwc_window *win) { (void)win; }
void lwc_xwayland_close_window(struct lwc_window *win) { (void)win; }
void lwc_xwayland_dismiss_popup(struct lwc_popup *popup) { (void)popup; }
void lwc_xwayland_init(struct lwc_server *server) { (void)server; }
void lwc_xwayland_finish(struct lwc_server *server) { (void)server; }

#endif
