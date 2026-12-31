#include "robot_wm.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

struct wlr_scene_tree *robot_layer_tree_for(struct robot_server *server,
		enum zwlr_layer_shell_v1_layer layer) {
	switch (layer) {
	case ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND: return server->layer_background;
	case ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM:     return server->layer_bottom;
	case ZWLR_LAYER_SHELL_V1_LAYER_TOP:        return server->layer_top;
	case ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY:
	default:                                   return server->layer_overlay;
	}
}

struct robot_layer_surface *robot_layer_find_focusable(struct robot_server *server) {
	static const enum zwlr_layer_shell_v1_layer order[] = {
		ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
		ZWLR_LAYER_SHELL_V1_LAYER_TOP,
		ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM,
		ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND,
	};

	for (size_t i = 0; i < sizeof(order) / sizeof(order[0]); i++) {
		struct robot_layer_surface *rl;
		wl_list_for_each(rl, &server->layer_surfaces, link) {
			if (rl->mapped && rl->layer == order[i] &&
					rl->layer_surface->current.keyboard_interactive ==
						ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE) {
				return rl;
			}
		}
	}
	return NULL;
}

static void notify_layer_output_and_scale(struct robot_layer_surface *rl,
		struct robot_output *out) {
	float out_scale = out->wlr_output->scale > 0.0f ? out->wlr_output->scale : 1.0f;
	bool out_changed = (rl->last_output != out->wlr_output);
	bool scale_changed = (fabsf(rl->last_cfg_scale - out_scale) > 0.001f);

	if (rl->layer_surface->output != out->wlr_output) {
		rl->layer_surface->output = out->wlr_output;
	}

	struct wlr_surface *surf = rl->layer_surface->surface;
	if (surf && (out_changed || scale_changed)) {
		/* Send enter(new) BEFORE leave(old) so client outputs_entered never dips to 0 */
		wlr_surface_send_enter(surf, out->wlr_output);
		if (rl->last_output && rl->last_output != out->wlr_output) {
			wlr_surface_send_leave(surf, rl->last_output);
		}
		wlr_fractional_scale_v1_notify_scale(surf, out_scale);
		wlr_surface_set_preferred_buffer_scale(surf, (int32_t)ceilf(out_scale));
		rl->last_output = out->wlr_output;
		rl->last_cfg_scale = out_scale;
	}
}

static void arrange_layer_pass(struct robot_server *server, struct robot_output *out,
		enum zwlr_layer_shell_v1_layer layer,
		const struct wlr_box *full_area, struct wlr_box *usable_area,
		bool exclusive_only) {
	struct robot_layer_surface *rl;
	wl_list_for_each(rl, &server->layer_surfaces, link) {
		if (!rl->scene_layer || !rl->layer_surface->initialized) {
			continue;
		}
		if (rl->layer_surface->current.layer != layer) {
			continue;
		}
		bool is_exclusive = rl->layer_surface->current.exclusive_zone > 0;
		if (is_exclusive != exclusive_only) {
			continue;
		}

		notify_layer_output_and_scale(rl, out);

		if (!exclusive_only && rl->layer_surface->current.exclusive_zone < 0) {
			struct wlr_box full_copy = *full_area;
			wlr_scene_layer_surface_v1_configure(rl->scene_layer, full_area, &full_copy);
		} else {
			wlr_scene_layer_surface_v1_configure(rl->scene_layer, full_area, usable_area);
		}
	}
}

void robot_layer_arrange(struct robot_server *server) {
	struct robot_output *out = server->active_output;
	if (!out) {
		return;
	}

	int lw = 0, lh = 0;
	robot_output_get_logical_size(out, &lw, &lh);
	if (lw <= 0 || lh <= 0) {
		return;
	}

	struct robot_layer_surface *rl;
	wl_list_for_each(rl, &server->layer_surfaces, link) {
		if (rl->layer_surface->output != out->wlr_output) {
			rl->layer_surface->output = out->wlr_output;
		}
		enum zwlr_layer_shell_v1_layer cur_layer = rl->layer_surface->current.layer;
		if (rl->layer != cur_layer) {
			rl->layer = cur_layer;
			wlr_scene_node_reparent(&rl->scene_layer->tree->node,
				robot_layer_tree_for(server, cur_layer));
		}
	}

	struct wlr_box full_area = {
		.x = out->layout_x,
		.y = out->layout_y,
		.width = lw,
		.height = lh,
	};
	struct wlr_box usable_area = full_area;

	static const enum zwlr_layer_shell_v1_layer order[] = {
		ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
		ZWLR_LAYER_SHELL_V1_LAYER_TOP,
		ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM,
		ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND,
	};

	for (size_t i = 0; i < sizeof(order) / sizeof(order[0]); i++) {
		arrange_layer_pass(server, out, order[i], &full_area, &usable_area, true);
	}
	for (size_t i = 0; i < sizeof(order) / sizeof(order[0]); i++) {
		arrange_layer_pass(server, out, order[i], &full_area, &usable_area, false);
	}

	out->usable_area = usable_area;
}

static void handle_layer_commit(struct wl_listener *listener, void *data) {
	struct robot_layer_surface *rl = wl_container_of(listener, rl, commit);
	struct robot_server *server = rl->server;
	(void)data;

	if (!rl->layer_surface->initialized) {
		return;
	}
	if (rl->layer_surface->initial_commit || rl->layer_surface->current.committed != 0) {
		robot_layer_arrange(server);
		robot_xdg_arrange_all(server);
		if (rl->mapped) {
			robot_wm_refocus_top(server);
		}
	}
}

static void handle_layer_map(struct wl_listener *listener, void *data) {
	struct robot_layer_surface *rl = wl_container_of(listener, rl, map);
	struct robot_server *server = rl->server;
	(void)data;

	rl->mapped = true;
	robot_layer_arrange(server);
	robot_xdg_arrange_all(server);
	robot_wm_refocus_top(server);
}

static void handle_layer_unmap(struct wl_listener *listener, void *data) {
	struct robot_layer_surface *rl = wl_container_of(listener, rl, unmap);
	struct robot_server *server = rl->server;
	(void)data;

	rl->mapped = false;
	robot_input_clear_surface_touches(server, rl->layer_surface->surface);
	if (server->focused_layer == rl) {
		server->focused_layer = NULL;
	}
	robot_layer_arrange(server);
	robot_xdg_arrange_all(server);
	robot_wm_refocus_top(server);
}

static void handle_layer_new_popup(struct wl_listener *listener, void *data) {
	(void)listener;
	(void)data;
}

static void handle_layer_destroy(struct wl_listener *listener, void *data) {
	struct robot_layer_surface *rl = wl_container_of(listener, rl, destroy);
	struct robot_server *server = rl->server;
	(void)data;

	wl_list_remove(&rl->map.link);
	wl_list_remove(&rl->unmap.link);
	wl_list_remove(&rl->commit.link);
	wl_list_remove(&rl->destroy.link);
	wl_list_remove(&rl->new_popup.link);
	wl_list_remove(&rl->link);

	if (server->focused_layer == rl) {
		server->focused_layer = NULL;
	}
	free(rl->namespace);
	free(rl);

	robot_layer_arrange(server);
	robot_xdg_arrange_all(server);
	robot_wm_refocus_top(server);
}

static void handle_new_layer_surface(struct wl_listener *listener, void *data) {
	struct robot_server *server = wl_container_of(listener, server, new_layer_surface);
	struct wlr_layer_surface_v1 *layer_surface = data;

	if (!layer_surface->output && server->active_output) {
		layer_surface->output = server->active_output->wlr_output;
	}
	if (!layer_surface->output) {
		wlr_layer_surface_v1_destroy(layer_surface);
		return;
	}

	struct robot_layer_surface *rl = calloc(1, sizeof(*rl));
	if (!rl) {
		return;
	}
	rl->server = server;
	rl->layer_surface = layer_surface;
	rl->layer = layer_surface->pending.layer;
	rl->namespace = strdup(layer_surface->namespace ? layer_surface->namespace : "");

	struct wlr_scene_tree *parent = robot_layer_tree_for(server, rl->layer);
	rl->scene_layer = wlr_scene_layer_surface_v1_create(parent, layer_surface);
	rl->scene_layer->tree->node.data = rl;
	layer_surface->data = rl;

	wl_list_insert(&server->layer_surfaces, &rl->link);

	rl->map.notify = handle_layer_map;
	wl_signal_add(&layer_surface->surface->events.map, &rl->map);
	rl->unmap.notify = handle_layer_unmap;
	wl_signal_add(&layer_surface->surface->events.unmap, &rl->unmap);
	rl->commit.notify = handle_layer_commit;
	wl_signal_add(&layer_surface->surface->events.commit, &rl->commit);
	rl->destroy.notify = handle_layer_destroy;
	wl_signal_add(&layer_surface->events.destroy, &rl->destroy);
	rl->new_popup.notify = handle_layer_new_popup;
	wl_signal_add(&layer_surface->events.new_popup, &rl->new_popup);
}

void robot_layer_init(struct robot_server *server) {
	server->layer_shell = wlr_layer_shell_v1_create(server->wl_display, 4);
	server->new_layer_surface.notify = handle_new_layer_surface;
	wl_signal_add(&server->layer_shell->events.new_surface, &server->new_layer_surface);
}

void robot_layer_finish(struct robot_server *server) {
	wl_list_remove(&server->new_layer_surface.link);
}
