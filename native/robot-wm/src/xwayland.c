#include "robot_wm.h"

#ifdef HAVE_XWAYLAND

#include <stdlib.h>
#include <wlr/xwayland.h>

struct robot_xwayland_view {
	struct robot_server *server;
	struct wlr_xwayland_surface *xsurface;
	struct wlr_scene_tree *scene_tree;

	struct wl_listener associate;
	struct wl_listener dissociate;
	struct wl_listener map;
	struct wl_listener unmap;
	struct wl_listener request_configure;
	struct wl_listener request_activate;
	struct wl_listener destroy;
};

static void configure_xview_viewport(struct robot_xwayland_view *view) {
	struct robot_server *server = view->server;
	if (!server->active_output || view->xsurface->override_redirect) {
		return;
	}
	int lw = 0, lh = 0;
	robot_output_get_logical_size(server->active_output, &lw, &lh);
	struct wlr_box box = server->active_output->usable_area;
	if (box.width <= 0 || box.height <= 0) {
		box = (struct wlr_box){0, 0, lw, lh};
	}
	wlr_xwayland_surface_configure(view->xsurface,
		(int16_t)box.x, (int16_t)box.y, (uint16_t)box.width, (uint16_t)box.height);
	if (view->scene_tree) {
		wlr_scene_node_set_position(&view->scene_tree->node, box.x, box.y);
	}
}

static void handle_xsurface_map(struct wl_listener *listener, void *data) {
	struct robot_xwayland_view *view = wl_container_of(listener, view, map);
	(void)data;

	struct wlr_scene_tree *parent = view->xsurface->override_redirect
		? view->server->layer_popups : view->server->layer_apps;
	view->scene_tree = wlr_scene_subsurface_tree_create(parent, view->xsurface->surface);
	if (view->xsurface->override_redirect) {
		wlr_scene_node_set_position(&view->scene_tree->node,
			view->xsurface->x, view->xsurface->y);
	} else {
		configure_xview_viewport(view);
		wlr_xwayland_surface_activate(view->xsurface, true);
		robot_wm_focus_surface(view->server, view->xsurface->surface);
	}
}

static void handle_xsurface_unmap(struct wl_listener *listener, void *data) {
	struct robot_xwayland_view *view = wl_container_of(listener, view, unmap);
	(void)data;
	if (view->scene_tree) {
		wlr_scene_node_destroy(&view->scene_tree->node);
		view->scene_tree = NULL;
	}
	robot_wm_refocus_top(view->server);
}

static void handle_xsurface_associate(struct wl_listener *listener, void *data) {
	struct robot_xwayland_view *view = wl_container_of(listener, view, associate);
	(void)data;
	view->map.notify = handle_xsurface_map;
	wl_signal_add(&view->xsurface->surface->events.map, &view->map);
	view->unmap.notify = handle_xsurface_unmap;
	wl_signal_add(&view->xsurface->surface->events.unmap, &view->unmap);
}

static void handle_xsurface_dissociate(struct wl_listener *listener, void *data) {
	struct robot_xwayland_view *view = wl_container_of(listener, view, dissociate);
	(void)data;
	wl_list_remove(&view->map.link);
	wl_list_remove(&view->unmap.link);
}

static void handle_xsurface_request_configure(struct wl_listener *listener, void *data) {
	struct robot_xwayland_view *view = wl_container_of(listener, view, request_configure);
	struct wlr_xwayland_surface_configure_event *ev = data;
	if (view->xsurface->override_redirect) {
		wlr_xwayland_surface_configure(view->xsurface, ev->x, ev->y, ev->width, ev->height);
	} else {
		configure_xview_viewport(view);
	}
}

static void handle_xsurface_request_activate(struct wl_listener *listener, void *data) {
	struct robot_xwayland_view *view = wl_container_of(listener, view, request_activate);
	(void)data;
	if (view->xsurface->surface && view->xsurface->surface->mapped) {
		wlr_xwayland_surface_activate(view->xsurface, true);
		robot_wm_focus_surface(view->server, view->xsurface->surface);
	}
}

static void handle_xsurface_destroy(struct wl_listener *listener, void *data) {
	struct robot_xwayland_view *view = wl_container_of(listener, view, destroy);
	(void)data;
	wl_list_remove(&view->associate.link);
	wl_list_remove(&view->dissociate.link);
	wl_list_remove(&view->request_configure.link);
	wl_list_remove(&view->request_activate.link);
	wl_list_remove(&view->destroy.link);
	if (view->scene_tree) {
		wlr_scene_node_destroy(&view->scene_tree->node);
	}
	free(view);
}

static void handle_xwayland_ready(struct wl_listener *listener, void *data) {
	struct robot_server *server = wl_container_of(listener, server, xwayland_ready);
	(void)data;
	wlr_xwayland_set_seat(server->xwayland, server->seat);
	if (server->xwayland->display_name) {
		setenv("DISPLAY", server->xwayland->display_name, 1);
		wlr_log(WLR_INFO, "XWayland ready on DISPLAY=%s", server->xwayland->display_name);
	}
}

static void handle_new_xwayland_surface(struct wl_listener *listener, void *data) {
	struct robot_server *server = wl_container_of(listener, server, new_xwayland_surface);
	struct wlr_xwayland_surface *xsurface = data;

	struct robot_xwayland_view *view = calloc(1, sizeof(*view));
	if (!view) {
		return;
	}
	view->server = server;
	view->xsurface = xsurface;

	view->associate.notify = handle_xsurface_associate;
	wl_signal_add(&xsurface->events.associate, &view->associate);
	view->dissociate.notify = handle_xsurface_dissociate;
	wl_signal_add(&xsurface->events.dissociate, &view->dissociate);
	view->request_configure.notify = handle_xsurface_request_configure;
	wl_signal_add(&xsurface->events.request_configure, &view->request_configure);
	view->request_activate.notify = handle_xsurface_request_activate;
	wl_signal_add(&xsurface->events.request_activate, &view->request_activate);
	view->destroy.notify = handle_xsurface_destroy;
	wl_signal_add(&xsurface->events.destroy, &view->destroy);
}

void robot_xwayland_init(struct robot_server *server) {
	if (!server->enable_xwayland) {
		return;
	}
	server->xwayland = wlr_xwayland_create(server->wl_display, server->compositor, true);
	if (!server->xwayland) {
		wlr_log(WLR_ERROR, "Failed to initialize XWayland");
		return;
	}
	server->xwayland_ready.notify = handle_xwayland_ready;
	wl_signal_add(&server->xwayland->events.ready, &server->xwayland_ready);
	server->new_xwayland_surface.notify = handle_new_xwayland_surface;
	wl_signal_add(&server->xwayland->events.new_surface, &server->new_xwayland_surface);
	if (server->xwayland->display_name) {
		setenv("DISPLAY", server->xwayland->display_name, 1);
	}
}

void robot_xwayland_finish(struct robot_server *server) {
	if (server->xwayland) {
		wl_list_remove(&server->xwayland_ready.link);
		wl_list_remove(&server->new_xwayland_surface.link);
		wlr_xwayland_destroy(server->xwayland);
		server->xwayland = NULL;
	}
}

#else

void robot_xwayland_init(struct robot_server *server) {
	if (server->enable_xwayland) {
		wlr_log(WLR_INFO, "XWayland requested but not compiled into robot-wm");
	}
}

void robot_xwayland_finish(struct robot_server *server) {
	(void)server;
}

#endif
