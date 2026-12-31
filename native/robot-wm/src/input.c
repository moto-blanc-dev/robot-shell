#include "robot_wm.h"

#include <libinput.h>
#include <libudev.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/interfaces/wlr_keyboard.h>

#ifndef KEY_ASSISTANT
#define KEY_ASSISTANT 0x247
#endif

static const struct wlr_keyboard_impl synthetic_kb_impl = {
	.name = "robot-wm-synthetic-keyboard",
};

static void update_seat_capabilities(struct robot_server *server) {
	uint32_t caps = WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD;
	if (!wl_list_empty(&server->touch_devices) || server->headless_mode) {
		caps |= WL_SEAT_CAPABILITY_TOUCH;
	}
	wlr_seat_set_capabilities(server->seat, caps);
}

/* --- Idle Notification & zwp_idle_inhibit_manager_v1 --- */

bool robot_input_is_idle_inhibited(struct robot_server *server) {
	struct robot_idle_inhibitor *inh;
	wl_list_for_each(inh, &server->idle_inhibitors, link) {
		if (!inh->inhibitor || !inh->inhibitor->surface || inh->inhibitor->surface->mapped) {
			return true;
		}
	}
	return false;
}

void robot_input_update_idle_inhibit(struct robot_server *server) {
	bool inhibited = robot_input_is_idle_inhibited(server);
	if (server->idle_notifier) {
		wlr_idle_notifier_v1_set_inhibited(server->idle_notifier, inhibited);
	}
	if (server->idle_timer) {
		if (!inhibited && server->idle_timeout_s > 0 && server->dpms_mode == ROBOT_DPMS_ON) {
			wl_event_source_timer_update(server->idle_timer, server->idle_timeout_s * 1000);
		} else {
			wl_event_source_timer_update(server->idle_timer, 0);
		}
	}
}

static void handle_idle_inhibitor_destroy(struct wl_listener *listener, void *data) {
	struct robot_idle_inhibitor *inh = wl_container_of(listener, inh, destroy);
	struct robot_server *server = inh->server;
	(void)data;
	wl_list_remove(&inh->destroy.link);
	wl_list_remove(&inh->link);
	free(inh);
	robot_input_update_idle_inhibit(server);
}

static void handle_new_idle_inhibitor(struct wl_listener *listener, void *data) {
	struct robot_server *server = wl_container_of(listener, server, new_idle_inhibitor);
	struct wlr_idle_inhibitor_v1 *wlr_inh = data;

	struct robot_idle_inhibitor *inh = calloc(1, sizeof(*inh));
	if (!inh) {
		return;
	}
	inh->server = server;
	inh->inhibitor = wlr_inh;
	inh->destroy.notify = handle_idle_inhibitor_destroy;
	wl_signal_add(&wlr_inh->events.destroy, &inh->destroy);
	wl_list_insert(&server->idle_inhibitors, &inh->link);
	robot_input_update_idle_inhibit(server);
}

static int handle_idle_timeout(void *data) {
	struct robot_server *server = data;
	if (server->idle_timeout_s > 0 && server->dpms_mode == ROBOT_DPMS_ON &&
			!robot_input_is_idle_inhibited(server)) {
		wlr_log(WLR_INFO, "Idle timeout (%ds) reached -> DPMS off", server->idle_timeout_s);
		robot_output_set_dpms_mode(server, ROBOT_DPMS_OFF, "idle");
	}
	return 0;
}

void robot_input_notify_activity(struct robot_server *server) {
	if (server->idle_notifier && server->seat) {
		wlr_idle_notifier_v1_notify_activity(server->idle_notifier, server->seat);
	}
	robot_input_update_idle_inhibit(server);
}

void robot_input_set_idle_timeout(struct robot_server *server, int seconds) {
	server->idle_timeout_s = seconds > 0 ? seconds : 0;
	robot_input_notify_activity(server);
}

/* --- Pointer Constraints (zwp_pointer_constraints_v1) --- */

void robot_input_update_pointer_constraint(struct robot_server *server,
		struct wlr_surface *focused_surface) {
	if (!server || !server->pointer_constraints) {
		return;
	}
	struct wlr_pointer_constraint_v1 *target = NULL;
	if (focused_surface) {
		target = wlr_pointer_constraints_v1_constraint_for_surface(
			server->pointer_constraints, focused_surface, server->seat);
	}
	if (server->active_constraint == target) {
		return;
	}
	if (server->active_constraint) {
		wlr_pointer_constraint_v1_send_deactivated(server->active_constraint);
		server->active_constraint = NULL;
	}
	if (target) {
		server->active_constraint = target;
		wlr_pointer_constraint_v1_send_activated(target);
	}
}

static void handle_pointer_constraint_destroy(struct wl_listener *listener, void *data) {
	struct robot_pointer_constraint *pc = wl_container_of(listener, pc, destroy);
	struct robot_server *server = pc->server;
	(void)data;
	if (server->active_constraint == pc->constraint) {
		server->active_constraint = NULL;
	}
	wl_list_remove(&pc->destroy.link);
	wl_list_remove(&pc->link);
	free(pc);
}

static void handle_new_pointer_constraint(struct wl_listener *listener, void *data) {
	struct robot_server *server = wl_container_of(listener, server, new_pointer_constraint);
	struct wlr_pointer_constraint_v1 *wlr_c = data;

	struct robot_pointer_constraint *pc = calloc(1, sizeof(*pc));
	if (!pc) {
		return;
	}
	pc->server = server;
	pc->constraint = wlr_c;
	pc->destroy.notify = handle_pointer_constraint_destroy;
	wl_signal_add(&wlr_c->events.destroy, &pc->destroy);
	wl_list_insert(&server->pointer_constraint_list, &pc->link);

	if (server->seat->pointer_state.focused_surface == wlr_c->surface ||
			server->seat->keyboard_state.focused_surface == wlr_c->surface) {
		robot_input_update_pointer_constraint(server, wlr_c->surface);
	}
}

/* --- Scene Hit-Testing & 1:1 Direct Multi-Touch (Zero Edge Hijacking!) --- */

void robot_input_surface_at(struct robot_server *server, double lx, double ly,
		struct wlr_surface **surface_out, double *sx_out, double *sy_out) {
	*surface_out = NULL;
	*sx_out = 0;
	*sy_out = 0;

	double sx = 0, sy = 0;
	struct wlr_scene_node *node = wlr_scene_node_at(&server->scene->tree.node, lx, ly, &sx, &sy);
	if (!node || node->type != WLR_SCENE_NODE_BUFFER) {
		return;
	}
	struct wlr_scene_buffer *sbuf = wlr_scene_buffer_from_node(node);
	struct wlr_scene_surface *ssurf = wlr_scene_surface_try_from_buffer(sbuf);
	if (!ssurf || !ssurf->surface) {
		return;
	}
	*surface_out = ssurf->surface;
	*sx_out = sx;
	*sy_out = sy;
}

static struct robot_touch_device *find_touch_device(struct robot_server *server,
		struct wlr_input_device *dev) {
	struct robot_touch_device *td;
	wl_list_for_each(td, &server->touch_devices, link) {
		if (td->device == dev) {
			return td;
		}
	}
	return NULL;
}

static int32_t alloc_seat_touch_id(struct robot_server *server) {
	int32_t id = ++server->next_seat_touch_id;
	if (id <= 0 || id > 0x7fff) {
		server->next_seat_touch_id = 1;
		id = 1;
	}
	for (size_t attempt = 0; attempt <= ROBOT_WM_MAX_TOUCH_POINTS; attempt++) {
		bool in_use = false;
		for (size_t i = 0; i < ROBOT_WM_MAX_TOUCH_POINTS; i++) {
			if (server->touch_points[i].active && server->touch_points[i].seat_id == id) {
				in_use = true;
				break;
			}
		}
		if (!in_use) {
			return id;
		}
		id = (id >= 0x7fff) ? 1 : id + 1;
		server->next_seat_touch_id = id;
	}
	return id;
}

static struct robot_touch_point *find_touch_slot(struct robot_server *server,
		struct wlr_touch *device, int32_t raw_id, bool create) {
	struct robot_touch_point *free_slot = NULL;
	for (size_t i = 0; i < ROBOT_WM_MAX_TOUCH_POINTS; i++) {
		if (server->touch_points[i].active &&
				server->touch_points[i].device == device &&
				server->touch_points[i].raw_id == raw_id) {
			return &server->touch_points[i];
		}
		if (!server->touch_points[i].active && !free_slot) {
			free_slot = &server->touch_points[i];
		}
	}
	if (create && free_slot) {
		memset(free_slot, 0, sizeof(*free_slot));
		free_slot->active = true;
		free_slot->device = device;
		free_slot->raw_id = raw_id;
		free_slot->seat_id = alloc_seat_touch_id(server);
		return free_slot;
	}
	return NULL;
}

static struct robot_output *resolve_touch_target_output(struct robot_server *server,
		struct wlr_touch *touch) {
	if (!server || !touch) {
		return NULL;
	}
	struct robot_output *target = server->active_output;
	struct robot_touch_device *td = find_touch_device(server, &touch->base);

	if (td && td->target_output_name && td->target_output_name[0]) {
		target = robot_output_find_by_name(server, td->target_output_name);
		if (!target) {
			return NULL;
		}
	}
	if (!target || !target->wlr_output || !target->wlr_output->enabled) {
		return NULL;
	}
	if (target->power_mode == ROBOT_DPMS_OFF) {
		return NULL;
	}
	if (server->active_output && target != server->active_output) {
		return NULL;
	}
	return target;
}

/*
 * Note on wlroots 0.20 touch rotation:
 * wlr_cursor's internal handle_touch_down / handle_touch_motion ALREADY applies
 * mapped_output->transform BEFORE emitting cursor->events.touch_down / touch_motion.
 * Do NOT double-rotate here!
 */
static bool touch_to_layout(struct robot_server *server, struct wlr_touch *touch,
		double norm_x, double norm_y, struct robot_output **out_target,
		double *lx, double *ly) {
	struct robot_output *target = resolve_touch_target_output(server, touch);
	if (!target) {
		return false;
	}

	struct wlr_box box = {0};
	wlr_output_layout_get_box(server->output_layout, target->wlr_output, &box);
	if (wlr_box_empty(&box)) {
		return false;
	}

	wlr_cursor_absolute_to_layout_coords(server->cursor, &touch->base, norm_x, norm_y, lx, ly);
	if (!isfinite(*lx) || !isfinite(*ly)) {
		return false;
	}

	/* Keep edge coordinates (e.g. norm == 1.0) strictly inside target output's scene box */
	double min_x = (double)box.x;
	double max_x = (double)(box.x + box.width) - 0.001;
	double min_y = (double)box.y;
	double max_y = (double)(box.y + box.height) - 0.001;
	if (*lx < min_x) *lx = min_x;
	if (*lx > max_x) *lx = max_x;
	if (*ly < min_y) *ly = min_y;
	if (*ly > max_y) *ly = max_y;

	if (out_target) {
		*out_target = target;
	}
	return true;
}

static void add_unique_seat_client(struct wlr_seat_client **list, size_t *count,
		size_t cap, struct wlr_seat_client *sc) {
	if (!sc || *count >= cap) {
		return;
	}
	for (size_t i = 0; i < *count; i++) {
		if (list[i] == sc) {
			return;
		}
	}
	list[(*count)++] = sc;
}

static void cancel_seat_client_touches(struct robot_server *server,
		struct wlr_seat_client *sc) {
	if (!server || !sc) {
		return;
	}
	struct wl_client *target_client = sc->client;
	for (size_t i = 0; i < ROBOT_WM_MAX_TOUCH_POINTS; i++) {
		if (!server->touch_points[i].active) {
			continue;
		}
		struct wlr_surface *surf = server->touch_points[i].surface;
		if (!surf || !surf->resource ||
				wl_resource_get_client(surf->resource) == target_client) {
			memset(&server->touch_points[i], 0, sizeof(server->touch_points[i]));
		}
	}
	wlr_seat_touch_notify_cancel(server->seat, sc);
}

static void cancel_touch_point_client(struct robot_server *server,
		struct robot_touch_point *pt) {
	if (!server || !pt || !pt->active) {
		return;
	}
	struct wlr_surface *surf = pt->surface;
	struct wlr_seat_client *sc = NULL;
	if (surf && surf->resource) {
		struct wl_client *client = wl_resource_get_client(surf->resource);
		sc = wlr_seat_client_for_wl_client(server->seat, client);
	}
	if (sc) {
		cancel_seat_client_touches(server, sc);
	} else {
		memset(pt, 0, sizeof(*pt));
	}
}

void robot_input_suppress_output_touch(struct robot_output *out, uint64_t duration_ms) {
	if (!out || duration_ms == 0) {
		return;
	}
	uint64_t deadline = robot_now_ms() + duration_ms;
	if (deadline > out->touch_suppress_until_ms) {
		out->touch_suppress_until_ms = deadline;
	}
}

void robot_input_clear_surface_touches(struct robot_server *server, struct wlr_surface *surface) {
	if (!server || !surface) {
		return;
	}
	struct wlr_surface *root = wlr_surface_get_root_surface(surface);
	struct wlr_seat_client *to_cancel[ROBOT_WM_MAX_TOUCH_POINTS];
	size_t n_cancel = 0;

	for (size_t i = 0; i < ROBOT_WM_MAX_TOUCH_POINTS; i++) {
		if (!server->touch_points[i].active) {
			continue;
		}
		struct wlr_surface *surf = server->touch_points[i].surface;
		if (!surf) {
			continue;
		}
		struct wlr_surface *pt_root = wlr_surface_get_root_surface(surf);
		if (surf == surface || pt_root == root) {
			if (surf->resource) {
				struct wl_client *client = wl_resource_get_client(surf->resource);
				struct wlr_seat_client *sc =
					wlr_seat_client_for_wl_client(server->seat, client);
				add_unique_seat_client(to_cancel, &n_cancel,
					ROBOT_WM_MAX_TOUCH_POINTS, sc);
			}
			memset(&server->touch_points[i], 0, sizeof(server->touch_points[i]));
		}
	}

	for (size_t i = 0; i < n_cancel; i++) {
		cancel_seat_client_touches(server, to_cancel[i]);
	}
}

void robot_input_cancel_all_touches(struct robot_server *server) {
	if (!server || !server->seat) {
		return;
	}
	struct wlr_seat_client *to_cancel[ROBOT_WM_MAX_TOUCH_POINTS * 2];
	size_t n_cancel = 0;

	for (size_t i = 0; i < ROBOT_WM_MAX_TOUCH_POINTS; i++) {
		if (!server->touch_points[i].active) {
			continue;
		}
		struct wlr_surface *surf = server->touch_points[i].surface;
		if (surf && surf->resource) {
			struct wl_client *client = wl_resource_get_client(surf->resource);
			struct wlr_seat_client *sc = wlr_seat_client_for_wl_client(server->seat, client);
			add_unique_seat_client(to_cancel, &n_cancel,
				ROBOT_WM_MAX_TOUCH_POINTS * 2, sc);
		}
		memset(&server->touch_points[i], 0, sizeof(server->touch_points[i]));
	}

	/* Safety net: also cancel any touch points tracked directly by wlr_seat */
	struct wlr_touch_point *tp;
	wl_list_for_each(tp, &server->seat->touch_state.touch_points, link) {
		add_unique_seat_client(to_cancel, &n_cancel,
			ROBOT_WM_MAX_TOUCH_POINTS * 2, tp->client);
	}

	for (size_t i = 0; i < n_cancel; i++) {
		wlr_seat_touch_notify_cancel(server->seat, to_cancel[i]);
	}
	server->touch_frame_dirty = false;
}

static void handle_touch_down(struct wl_listener *listener, void *data) {
	struct robot_server *server = wl_container_of(listener, server, cursor_touch_down);
	struct wlr_touch_down_event *ev = data;

	if (server->dpms_mode == ROBOT_DPMS_OFF) {
		return;
	}

	struct robot_output *target = NULL;
	double lx = 0, ly = 0;
	if (!touch_to_layout(server, ev->touch, ev->x, ev->y, &target, &lx, &ly)) {
		return;
	}

	/*
	 * Drop touches arriving while incoming panel is held dark for fold reveal
	 * or during post-switch/resume Goodix THP + OLED emission settle window.
	 * Because no slot is created here, subsequent motion/up for this touch_id
	 * is also ignored until the finger lifts.
	 */
	uint64_t now_ms = robot_now_ms();
	if (target->pending_fold_reveal || now_ms < target->touch_suppress_until_ms) {
		if (server->debug_touch) {
			wlr_log(WLR_INFO,
				"[touch-dbg] SUPPRESSED DOWN raw_id=%d dev='%s' out=%s reveal=%d settle_rem=%llums",
				ev->touch_id,
				ev->touch->base.name ? ev->touch->base.name : "?",
				target->wlr_output->name ? target->wlr_output->name : "?",
				target->pending_fold_reveal ? 1 : 0,
				now_ms < target->touch_suppress_until_ms
					? (unsigned long long)(target->touch_suppress_until_ms - now_ms) : 0ULL);
		}
		return;
	}

	robot_input_notify_activity(server);

	struct wlr_surface *surface = NULL;
	double sx = 0, sy = 0;
	robot_input_surface_at(server, lx, ly, &surface, &sx, &sy);

	if (server->debug_touch) {
		wlr_log(WLR_INFO,
			"[touch-dbg] DOWN raw_id=%d dev='%s' out=%s norm=(%.4f,%.4f) px=(%.1f,%.1f) local=(%.1f,%.1f) hit=%p",
			ev->touch_id,
			ev->touch->base.name ? ev->touch->base.name : "?",
			target->wlr_output->name ? target->wlr_output->name : "?",
			ev->x, ev->y, lx, ly, sx, sy, (void *)surface);
	}
	if (!surface) {
		return;
	}

	/* If this (device, raw_id) was somehow still open, close it cleanly first */
	struct robot_touch_point *stale = find_touch_slot(server, ev->touch, ev->touch_id, false);
	if (stale) {
		int32_t old_seat_id = stale->seat_id;
		memset(stale, 0, sizeof(*stale));
		wlr_seat_touch_notify_up(server->seat, ev->time_msec, old_seat_id);
		wlr_seat_touch_notify_frame(server->seat);
	}

	struct robot_touch_point *pt = find_touch_slot(server, ev->touch, ev->touch_id, true);
	if (!pt) {
		wlr_log(WLR_ERROR, "Touch slot table full (max=%d), dropping raw_id=%d",
			ROBOT_WM_MAX_TOUCH_POINTS, ev->touch_id);
		return;
	}

	struct robot_window *win = robot_window_from_surface(server, surface);
	if (win && win != server->focused_window) {
		robot_window_focus(server, win);
	} else {
		struct wlr_layer_surface_v1 *ls =
			wlr_layer_surface_v1_try_from_wlr_surface(wlr_surface_get_root_surface(surface));
		if (ls && ls->current.keyboard_interactive !=
				ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE) {
			robot_wm_focus_surface(server, ls->surface);
		}
	}

	pt->surface = surface;
	pt->sx = sx;
	pt->sy = sy;
	wlr_seat_touch_notify_down(server->seat, surface, ev->time_msec, pt->seat_id, sx, sy);
	server->touch_frame_dirty = true;
}

static void handle_touch_motion(struct wl_listener *listener, void *data) {
	struct robot_server *server = wl_container_of(listener, server, cursor_touch_motion);
	struct wlr_touch_motion_event *ev = data;

	struct robot_touch_point *pt = find_touch_slot(server, ev->touch, ev->touch_id, false);
	if (!pt || !pt->surface) {
		return;
	}

	if (server->dpms_mode == ROBOT_DPMS_OFF) {
		cancel_touch_point_client(server, pt);
		return;
	}

	struct robot_output *target = NULL;
	double lx = 0, ly = 0;
	if (!touch_to_layout(server, ev->touch, ev->x, ev->y, &target, &lx, &ly)) {
		cancel_touch_point_client(server, pt);
		return;
	}

	robot_input_notify_activity(server);

	struct wlr_surface *hit = NULL;
	double sx = 0, sy = 0;
	robot_input_surface_at(server, lx, ly, &hit, &sx, &sy);
	if (hit == pt->surface) {
		pt->sx = sx;
		pt->sy = sy;
	} else {
		struct wlr_surface *root = wlr_surface_get_root_surface(pt->surface);
		struct robot_window *win = robot_window_from_surface(server, root);
		int nx = 0, ny = 0;
		if (win && win->scene_tree) {
			wlr_scene_node_coords(&win->scene_tree->node, &nx, &ny);
			pt->sx = lx - nx;
			pt->sy = ly - ny;
		} else {
			struct wlr_layer_surface_v1 *ls =
				wlr_layer_surface_v1_try_from_wlr_surface(root);
			if (ls && ls->data) {
				struct robot_layer_surface *rl = ls->data;
				if (rl->scene_layer) {
					wlr_scene_node_coords(&rl->scene_layer->tree->node, &nx, &ny);
					pt->sx = lx - nx;
					pt->sy = ly - ny;
				}
			}
		}
	}

	wlr_seat_touch_notify_motion(server->seat, ev->time_msec, pt->seat_id, pt->sx, pt->sy);
	server->touch_frame_dirty = true;
}

static void handle_touch_up(struct wl_listener *listener, void *data) {
	struct robot_server *server = wl_container_of(listener, server, cursor_touch_up);
	struct wlr_touch_up_event *ev = data;

	struct robot_touch_point *pt = find_touch_slot(server, ev->touch, ev->touch_id, false);
	if (!pt) {
		return;
	}
	int32_t seat_id = pt->seat_id;
	memset(pt, 0, sizeof(*pt));
	wlr_seat_touch_notify_up(server->seat, ev->time_msec, seat_id);
	server->touch_frame_dirty = true;
}

static void handle_touch_cancel(struct wl_listener *listener, void *data) {
	struct robot_server *server = wl_container_of(listener, server, cursor_touch_cancel);
	struct wlr_touch_cancel_event *ev = data;

	struct robot_touch_point *pt = find_touch_slot(server, ev->touch, ev->touch_id, false);
	if (!pt) {
		return;
	}
	cancel_touch_point_client(server, pt);
}

static void handle_touch_frame(struct wl_listener *listener, void *data) {
	struct robot_server *server = wl_container_of(listener, server, cursor_touch_frame);
	(void)data;
	if (!server->touch_frame_dirty) {
		return;
	}
	server->touch_frame_dirty = false;
	wlr_seat_touch_notify_frame(server->seat);
}

/* --- Pointer + Relative Pointer + Pointer Constraints --- */

static void process_cursor_motion(struct robot_server *server, uint32_t time_msec) {
	struct wlr_surface *surface = NULL;
	double sx = 0, sy = 0;
	robot_input_surface_at(server, server->cursor->x, server->cursor->y, &surface, &sx, &sy);
	if (surface) {
		wlr_seat_pointer_notify_enter(server->seat, surface, sx, sy);
		wlr_seat_pointer_notify_motion(server->seat, time_msec, sx, sy);
	} else {
		wlr_seat_pointer_clear_focus(server->seat);
	}
	robot_input_update_pointer_constraint(server, surface);
}

static void handle_cursor_motion(struct wl_listener *listener, void *data) {
	struct robot_server *server = wl_container_of(listener, server, cursor_motion);
	struct wlr_pointer_motion_event *ev = data;
	robot_input_notify_activity(server);

	if (server->relative_pointer_mgr) {
		wlr_relative_pointer_manager_v1_send_relative_motion(
			server->relative_pointer_mgr, server->seat,
			(uint64_t)ev->time_msec * 1000ULL,
			ev->delta_x, ev->delta_y,
			ev->unaccel_dx, ev->unaccel_dy);
	}

	if (server->active_constraint &&
			server->active_constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED) {
		return;
	}

	wlr_cursor_move(server->cursor, &ev->pointer->base, ev->delta_x, ev->delta_y);
	process_cursor_motion(server, ev->time_msec);
}

static void handle_cursor_motion_absolute(struct wl_listener *listener, void *data) {
	struct robot_server *server = wl_container_of(listener, server, cursor_motion_absolute);
	struct wlr_pointer_motion_absolute_event *ev = data;
	robot_input_notify_activity(server);
	if (server->active_constraint &&
			server->active_constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED) {
		return;
	}
	wlr_cursor_warp_absolute(server->cursor, &ev->pointer->base, ev->x, ev->y);
	process_cursor_motion(server, ev->time_msec);
}

static void handle_cursor_button(struct wl_listener *listener, void *data) {
	struct robot_server *server = wl_container_of(listener, server, cursor_button);
	struct wlr_pointer_button_event *ev = data;
	robot_input_notify_activity(server);

	if (ev->state == WL_POINTER_BUTTON_STATE_PRESSED) {
		struct wlr_surface *surface = NULL;
		double sx = 0, sy = 0;
		robot_input_surface_at(server, server->cursor->x, server->cursor->y,
			&surface, &sx, &sy);
		if (surface) {
			struct robot_window *win = robot_window_from_surface(server, surface);
			if (win) {
				robot_window_focus(server, win);
			} else {
				struct wlr_layer_surface_v1 *ls =
					wlr_layer_surface_v1_try_from_wlr_surface(
						wlr_surface_get_root_surface(surface));
				if (ls && ls->current.keyboard_interactive !=
						ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE) {
					robot_wm_focus_surface(server, ls->surface);
				}
			}
		}
	}
	wlr_seat_pointer_notify_button(server->seat, ev->time_msec, ev->button, ev->state);
}

static void handle_cursor_axis(struct wl_listener *listener, void *data) {
	struct robot_server *server = wl_container_of(listener, server, cursor_axis);
	struct wlr_pointer_axis_event *ev = data;
	robot_input_notify_activity(server);
	wlr_seat_pointer_notify_axis(server->seat, ev->time_msec, ev->orientation,
		ev->delta, ev->delta_discrete, ev->source, ev->relative_direction);
}

static void handle_cursor_frame(struct wl_listener *listener, void *data) {
	struct robot_server *server = wl_container_of(listener, server, cursor_frame);
	(void)data;
	wlr_seat_pointer_notify_frame(server->seat);
}

/* --- Hardware Keys (Power, Volume, Assistant) & Keyboard Forwarding --- */

static int handle_power_long_press_timer(void *data) {
	struct robot_server *server = data;
	if (server->power_key_down) {
		server->power_long_press_fired = true;
		robot_ipc_broadcast_hw_key(server, "power", "long_press",
			KEY_POWER, robot_now_ms());
	}
	return 0;
}

static bool handle_hardware_key(struct robot_server *server, struct wlr_keyboard *kb,
		uint32_t time_msec, uint32_t keycode, enum wl_keyboard_key_state state) {
	bool pressed = (state == WL_KEYBOARD_KEY_STATE_PRESSED);
	uint64_t ts = robot_now_ms();

	switch (keycode) {
	case KEY_POWER:
		if (pressed) {
			if (!server->power_key_down) {
				server->power_key_down = true;
				server->power_long_press_fired = false;
				server->power_press_time_msec = (uint32_t)ts;
				wl_event_source_timer_update(server->power_long_timer,
					ROBOT_WM_POWER_LONG_MS);

				/*
				 * Wake handling when display is off/doze:
				 * - In local mode (or local power_key_mode), wake active panel immediately.
				 * - In android+bridge mode, let Android PowerManagerService pick the right
				 *   display via display_power <0|1> on, guarded by a 1500ms safety watchdog!
				 */
				if (server->dpms_mode != ROBOT_DPMS_ON) {
					if (server->display_control == ROBOT_DISPLAY_CTRL_ANDROID &&
							server->power_key_mode == ROBOT_POWER_KEY_BRIDGE) {
						robot_output_arm_power_wake_watchdog(server);
					} else {
						robot_output_set_dpms_mode(server, ROBOT_DPMS_ON, "power_key");
					}
					/* Suppress local DPMS-off toggle on the matching release */
					server->power_long_press_fired = true;
				}
				robot_ipc_broadcast_hw_key(server, "power", "press", keycode, ts);
			}
		} else {
			wl_event_source_timer_update(server->power_long_timer, 0);
			bool was_long_or_wake = server->power_long_press_fired;
			server->power_key_down = false;
			server->power_long_press_fired = false;
			robot_ipc_broadcast_hw_key(server, "power", "release", keycode, ts);

			if (!was_long_or_wake && server->power_key_mode == ROBOT_POWER_KEY_LOCAL &&
					server->display_control == ROBOT_DISPLAY_CTRL_LOCAL) {
				/* Standalone fallback before robot-linux-bridge claims power key */
				if (server->dpms_mode == ROBOT_DPMS_ON) {
					robot_output_set_dpms_mode(server, ROBOT_DPMS_OFF, "power_key");
				} else {
					robot_output_set_dpms_mode(server, ROBOT_DPMS_ON, "power_key");
				}
			}
		}
		/* Forward KEY_POWER to focused Wayland client (Waydroid/Android) as well */
		if (kb) {
			wlr_seat_set_keyboard(server->seat, kb);
			wlr_seat_keyboard_notify_key(server->seat, time_msec, keycode, state);
		}
		return true;

	case KEY_VOLUMEUP:
		robot_input_notify_activity(server);
		robot_ipc_broadcast_hw_key(server, "volume_up",
			pressed ? "press" : "release", keycode, ts);
		if (kb) {
			wlr_seat_set_keyboard(server->seat, kb);
			wlr_seat_keyboard_notify_key(server->seat, time_msec, keycode, state);
		}
		return true;

	case KEY_VOLUMEDOWN:
		robot_input_notify_activity(server);
		robot_ipc_broadcast_hw_key(server, "volume_down",
			pressed ? "press" : "release", keycode, ts);
		if (kb) {
			wlr_seat_set_keyboard(server->seat, kb);
			wlr_seat_keyboard_notify_key(server->seat, time_msec, keycode, state);
		}
		return true;

	case KEY_SEARCH:
	case KEY_ASSISTANT:
		robot_input_notify_activity(server);
		robot_ipc_broadcast_hw_key(server, "assistant",
			pressed ? "press" : "release", keycode, ts);
		if (kb) {
			wlr_seat_set_keyboard(server->seat, kb);
			wlr_seat_keyboard_notify_key(server->seat, time_msec, keycode, state);
		}
		return true;

	default:
		return false;
	}
}

static bool handle_vt_switch_shortcut(struct robot_server *server,
		struct wlr_keyboard *kb, uint32_t keycode) {
	if (!server->session) {
		return false;
	}
	uint32_t mods = wlr_keyboard_get_modifiers(kb);
	if ((mods & (WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT)) !=
			(WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT)) {
		return false;
	}
	if (keycode >= KEY_F1 && keycode <= KEY_F10) {
		unsigned int vt = (keycode - KEY_F1) + 1;
		wlr_session_change_vt(server->session, vt);
		return true;
	}
	return false;
}

static void handle_keyboard_modifiers(struct wl_listener *listener, void *data) {
	struct robot_keyboard *kb = wl_container_of(listener, kb, modifiers);
	(void)data;
	wlr_seat_set_keyboard(kb->server->seat, kb->wlr_keyboard);
	wlr_seat_keyboard_notify_modifiers(kb->server->seat, &kb->wlr_keyboard->modifiers);
}

static void handle_keyboard_key(struct wl_listener *listener, void *data) {
	struct robot_keyboard *kb = wl_container_of(listener, kb, key);
	struct robot_server *server = kb->server;
	struct wlr_keyboard_key_event *ev = data;

	if (handle_hardware_key(server, kb->wlr_keyboard, ev->time_msec, ev->keycode, ev->state)) {
		return;
	}

	if (server->dpms_mode == ROBOT_DPMS_OFF) {
		return;
	}
	robot_input_notify_activity(server);

	if (ev->state == WL_KEYBOARD_KEY_STATE_PRESSED &&
			handle_vt_switch_shortcut(server, kb->wlr_keyboard, ev->keycode)) {
		return;
	}

	wlr_seat_set_keyboard(server->seat, kb->wlr_keyboard);
	wlr_seat_keyboard_notify_key(server->seat, ev->time_msec, ev->keycode, ev->state);
}

static void handle_keyboard_destroy(struct wl_listener *listener, void *data) {
	struct robot_keyboard *kb = wl_container_of(listener, kb, destroy);
	(void)data;
	wl_list_remove(&kb->modifiers.link);
	wl_list_remove(&kb->key.link);
	wl_list_remove(&kb->destroy.link);
	wl_list_remove(&kb->link);
	free(kb);
}

static void attach_keyboard(struct robot_server *server, struct wlr_keyboard *wlr_kb) {
	wlr_keyboard_set_keymap(wlr_kb, server->xkb_keymap);
	wlr_keyboard_set_repeat_info(wlr_kb, 25, 400);

	struct robot_keyboard *kb = calloc(1, sizeof(*kb));
	if (!kb) {
		return;
	}
	kb->server = server;
	kb->wlr_keyboard = wlr_kb;

	kb->modifiers.notify = handle_keyboard_modifiers;
	wl_signal_add(&wlr_kb->events.modifiers, &kb->modifiers);
	kb->key.notify = handle_keyboard_key;
	wl_signal_add(&wlr_kb->events.key, &kb->key);
	kb->destroy.notify = handle_keyboard_destroy;
	wl_signal_add(&wlr_kb->base.events.destroy, &kb->destroy);

	wl_list_insert(&server->keyboards, &kb->link);
	wlr_seat_set_keyboard(server->seat, wlr_kb);
	update_seat_capabilities(server);
}

/* --- Goodix Touch Device udev WL_OUTPUT Mapping --- */

static char *detect_touch_output_name(struct wlr_input_device *device) {
	if (wlr_input_device_is_libinput(device)) {
		struct libinput_device *li_dev = wlr_libinput_get_device_handle(device);
		if (li_dev) {
			struct udev_device *udev_dev = libinput_device_get_udev_device(li_dev);
			if (udev_dev) {
				const char *wl_out = udev_device_get_property_value(udev_dev, "WL_OUTPUT");
				char *copy = wl_out && wl_out[0] ? strdup(wl_out) : NULL;
				if (!copy) {
					const char *id_path = udev_device_get_property_value(udev_dev, "ID_PATH");
					const char *syspath = udev_device_get_syspath(udev_dev);
					if ((id_path && strstr(id_path, "888000.spi")) ||
							(syspath && strstr(syspath, "888000.spi"))) {
						copy = strdup("DSI-1");
					} else if ((id_path && strstr(id_path, "a90000.spi")) ||
							(syspath && strstr(syspath, "a90000.spi"))) {
						copy = strdup("DSI-2");
					}
				}
				udev_device_unref(udev_dev);
				if (copy) {
					return copy;
				}
			}
		}
	}

	struct wlr_touch *touch = wlr_touch_from_input_device(device);
	if (touch->output_name && touch->output_name[0]) {
		return strdup(touch->output_name);
	}
	if (device->name) {
		if (strstr(device->name, "9916")) return strdup("DSI-1");
		if (strstr(device->name, "9966")) return strdup("DSI-2");
	}
	return NULL;
}

static void set_touch_device_send_events(struct wlr_input_device *device, bool enable) {
	if (!device || !wlr_input_device_is_libinput(device)) {
		return;
	}
	struct libinput_device *li_dev = wlr_libinput_get_device_handle(device);
	if (!li_dev) {
		return;
	}
	uint32_t modes = libinput_device_config_send_events_get_modes(li_dev);
	if (enable) {
		if (libinput_device_config_send_events_get_mode(li_dev) !=
				LIBINPUT_CONFIG_SEND_EVENTS_ENABLED) {
			libinput_device_config_send_events_set_mode(li_dev,
				LIBINPUT_CONFIG_SEND_EVENTS_ENABLED);
		}
	} else if (modes & LIBINPUT_CONFIG_SEND_EVENTS_DISABLED) {
		if (libinput_device_config_send_events_get_mode(li_dev) !=
				LIBINPUT_CONFIG_SEND_EVENTS_DISABLED) {
			libinput_device_config_send_events_set_mode(li_dev,
				LIBINPUT_CONFIG_SEND_EVENTS_DISABLED);
		}
	}
}

void robot_input_disable_all_touch_devices(struct robot_server *server) {
	if (!server) {
		return;
	}
	struct robot_touch_device *td;
	wl_list_for_each(td, &server->touch_devices, link) {
		set_touch_device_send_events(td->device, false);
	}
}

void robot_input_remap_touch_devices(struct robot_server *server) {
	bool dpms_lit = (server->dpms_mode != ROBOT_DPMS_OFF);
	if (dpms_lit && server->active_output && server->active_output->wlr_output->enabled &&
			server->active_output->power_mode != ROBOT_DPMS_OFF) {
		wlr_cursor_map_to_output(server->cursor, server->active_output->wlr_output);
	} else {
		wlr_cursor_map_to_output(server->cursor, NULL);
	}

	struct robot_touch_device *td;
	wl_list_for_each(td, &server->touch_devices, link) {
		struct robot_output *target = NULL;
		if (td->target_output_name && td->target_output_name[0]) {
			target = robot_output_find_by_name(server, td->target_output_name);
		} else {
			target = server->active_output;
		}
		bool allow = dpms_lit && target && target->wlr_output &&
			target->wlr_output->enabled &&
			target->power_mode != ROBOT_DPMS_OFF &&
			(!server->active_output || target == server->active_output);
		if (allow) {
			wlr_cursor_map_input_to_output(server->cursor, td->device, target->wlr_output);
			set_touch_device_send_events(td->device, true);
			wlr_log(WLR_INFO, "Mapped touch '%s' -> output %s (transform=%s)",
				td->device->name ? td->device->name : "?",
				target->wlr_output->name,
				robot_transform_to_str(target->wlr_output->transform));
		} else {
			wlr_cursor_map_input_to_output(server->cursor, td->device, NULL);
			set_touch_device_send_events(td->device, false);
			wlr_log(WLR_INFO, "Disabled/unmapped touch '%s' (target=%s)",
				td->device->name ? td->device->name : "?",
				td->target_output_name ? td->target_output_name : "active");
		}
	}
}

static void handle_touch_device_destroy(struct wl_listener *listener, void *data) {
	struct robot_touch_device *td = wl_container_of(listener, td, destroy);
	struct robot_server *server = td->server;
	struct wlr_touch *touch = wlr_touch_from_input_device(td->device);
	(void)data;

	struct wlr_seat_client *to_cancel[ROBOT_WM_MAX_TOUCH_POINTS];
	size_t n_cancel = 0;
	for (size_t i = 0; i < ROBOT_WM_MAX_TOUCH_POINTS; i++) {
		if (!server->touch_points[i].active || server->touch_points[i].device != touch) {
			continue;
		}
		struct wlr_surface *surf = server->touch_points[i].surface;
		if (surf && surf->resource) {
			struct wl_client *client = wl_resource_get_client(surf->resource);
			struct wlr_seat_client *sc = wlr_seat_client_for_wl_client(server->seat, client);
			add_unique_seat_client(to_cancel, &n_cancel, ROBOT_WM_MAX_TOUCH_POINTS, sc);
		}
		memset(&server->touch_points[i], 0, sizeof(server->touch_points[i]));
	}
	for (size_t i = 0; i < n_cancel; i++) {
		cancel_seat_client_touches(server, to_cancel[i]);
	}

	wl_list_remove(&td->destroy.link);
	wl_list_remove(&td->link);
	free(td->target_output_name);
	free(td);
	update_seat_capabilities(server);
}

static void handle_switch_toggle(struct wl_listener *listener, void *data) {
	struct robot_switch_device *sw = wl_container_of(listener, sw, toggle);
	struct wlr_switch_toggle_event *ev = data;
	robot_fold_handle_switch_toggle(sw->server, ev->switch_type, ev->switch_state);
}

static void handle_switch_destroy(struct wl_listener *listener, void *data) {
	struct robot_switch_device *sw = wl_container_of(listener, sw, destroy);
	(void)data;
	wl_list_remove(&sw->toggle.link);
	wl_list_remove(&sw->destroy.link);
	wl_list_remove(&sw->link);
	free(sw);
}

static void handle_new_input(struct wl_listener *listener, void *data) {
	struct robot_server *server = wl_container_of(listener, server, new_input);
	struct wlr_input_device *device = data;

	wlr_log(WLR_INFO, "New input device: '%s' (type=%d)",
		device->name ? device->name : "?", device->type);

	switch (device->type) {
	case WLR_INPUT_DEVICE_KEYBOARD:
		attach_keyboard(server, wlr_keyboard_from_input_device(device));
		break;

	case WLR_INPUT_DEVICE_POINTER:
		wlr_cursor_attach_input_device(server->cursor, device);
		update_seat_capabilities(server);
		break;

	case WLR_INPUT_DEVICE_TOUCH: {
		wlr_cursor_attach_input_device(server->cursor, device);
		struct robot_touch_device *td = calloc(1, sizeof(*td));
		if (td) {
			td->server = server;
			td->device = device;
			td->target_output_name = detect_touch_output_name(device);
			td->destroy.notify = handle_touch_device_destroy;
			wl_signal_add(&device->events.destroy, &td->destroy);
			wl_list_insert(&server->touch_devices, &td->link);
			robot_input_remap_touch_devices(server);
		}
		update_seat_capabilities(server);
		break;
	}

	case WLR_INPUT_DEVICE_SWITCH: {
		struct robot_switch_device *sw = calloc(1, sizeof(*sw));
		if (sw) {
			sw->server = server;
			sw->wlr_switch = wlr_switch_from_input_device(device);
			sw->toggle.notify = handle_switch_toggle;
			wl_signal_add(&sw->wlr_switch->events.toggle, &sw->toggle);
			sw->destroy.notify = handle_switch_destroy;
			wl_signal_add(&device->events.destroy, &sw->destroy);
			wl_list_insert(&server->switch_devices, &sw->link);
		}
		break;
	}

	default:
		break;
	}
}

static void handle_new_virtual_keyboard(struct wl_listener *listener, void *data) {
	struct robot_server *server = wl_container_of(listener, server, new_virtual_keyboard);
	struct wlr_virtual_keyboard_v1 *vkb = data;
	attach_keyboard(server, &vkb->keyboard);
}

static void handle_request_cursor(struct wl_listener *listener, void *data) {
	struct robot_server *server = wl_container_of(listener, server, request_cursor);
	struct wlr_seat_pointer_request_set_cursor_event *ev = data;
	if (server->seat->pointer_state.focused_client == ev->seat_client) {
		wlr_cursor_set_surface(server->cursor, ev->surface, ev->hotspot_x, ev->hotspot_y);
	}
}

static void handle_request_set_selection(struct wl_listener *listener, void *data) {
	struct robot_server *server = wl_container_of(listener, server, request_set_selection);
	struct wlr_seat_request_set_selection_event *ev = data;
	wlr_seat_set_selection(server->seat, ev->source, ev->serial);
}

bool robot_input_send_key(struct robot_server *server, uint32_t keycode,
		int pressed_state, uint32_t modifiers) {
	struct wlr_keyboard *kb = wlr_seat_get_keyboard(server->seat);
	if (!kb && server->synthetic_keyboard) {
		wlr_seat_set_keyboard(server->seat, server->synthetic_keyboard);
		kb = server->synthetic_keyboard;
	}
	if (!kb) {
		return false;
	}

	uint32_t ts = (uint32_t)robot_now_ms();
	struct wlr_keyboard_modifiers prev_mods = kb->modifiers;
	bool mod_override = (modifiers != 0);

	if (mod_override) {
		struct wlr_keyboard_modifiers tmp = prev_mods;
		tmp.depressed |= modifiers;
		wlr_seat_keyboard_notify_modifiers(server->seat, &tmp);
	}

	if (pressed_state < 0) {
		wlr_seat_keyboard_notify_key(server->seat, ts, keycode,
			WL_KEYBOARD_KEY_STATE_PRESSED);
		wlr_seat_keyboard_notify_key(server->seat, ts + 1, keycode,
			WL_KEYBOARD_KEY_STATE_RELEASED);
	} else {
		wlr_seat_keyboard_notify_key(server->seat, ts, keycode,
			pressed_state ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);
	}

	if (mod_override) {
		wlr_seat_keyboard_notify_modifiers(server->seat, &prev_mods);
	}
	return true;
}

void robot_input_init(struct robot_server *server) {
	server->seat = wlr_seat_create(server->wl_display, "seat0");
	server->cursor = wlr_cursor_create();
	wlr_cursor_attach_output_layout(server->cursor, server->output_layout);
	server->cursor_mgr = wlr_xcursor_manager_create(NULL, 24);

	server->xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	server->xkb_keymap = xkb_keymap_new_from_names(
		server->xkb_ctx, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);

	server->synthetic_keyboard = calloc(1, sizeof(*server->synthetic_keyboard));
	if (server->synthetic_keyboard) {
		wlr_keyboard_init(server->synthetic_keyboard, &synthetic_kb_impl, "robot-wm-synth-kb");
		wlr_keyboard_set_keymap(server->synthetic_keyboard, server->xkb_keymap);
		wlr_seat_set_keyboard(server->seat, server->synthetic_keyboard);
	}

	server->new_input.notify = handle_new_input;
	wl_signal_add(&server->backend->events.new_input, &server->new_input);

	server->virtual_kb_mgr = wlr_virtual_keyboard_manager_v1_create(server->wl_display);
	server->new_virtual_keyboard.notify = handle_new_virtual_keyboard;
	wl_signal_add(&server->virtual_kb_mgr->events.new_virtual_keyboard,
		&server->new_virtual_keyboard);

	if (server->idle_inhibit_mgr) {
		server->new_idle_inhibitor.notify = handle_new_idle_inhibitor;
		wl_signal_add(&server->idle_inhibit_mgr->events.new_inhibitor,
			&server->new_idle_inhibitor);
	}
	if (server->pointer_constraints) {
		server->new_pointer_constraint.notify = handle_new_pointer_constraint;
		wl_signal_add(&server->pointer_constraints->events.new_constraint,
			&server->new_pointer_constraint);
	}

	server->cursor_motion.notify = handle_cursor_motion;
	wl_signal_add(&server->cursor->events.motion, &server->cursor_motion);
	server->cursor_motion_absolute.notify = handle_cursor_motion_absolute;
	wl_signal_add(&server->cursor->events.motion_absolute, &server->cursor_motion_absolute);
	server->cursor_button.notify = handle_cursor_button;
	wl_signal_add(&server->cursor->events.button, &server->cursor_button);
	server->cursor_axis.notify = handle_cursor_axis;
	wl_signal_add(&server->cursor->events.axis, &server->cursor_axis);
	server->cursor_frame.notify = handle_cursor_frame;
	wl_signal_add(&server->cursor->events.frame, &server->cursor_frame);

	server->cursor_touch_down.notify = handle_touch_down;
	wl_signal_add(&server->cursor->events.touch_down, &server->cursor_touch_down);
	server->cursor_touch_up.notify = handle_touch_up;
	wl_signal_add(&server->cursor->events.touch_up, &server->cursor_touch_up);
	server->cursor_touch_motion.notify = handle_touch_motion;
	wl_signal_add(&server->cursor->events.touch_motion, &server->cursor_touch_motion);
	server->cursor_touch_cancel.notify = handle_touch_cancel;
	wl_signal_add(&server->cursor->events.touch_cancel, &server->cursor_touch_cancel);
	server->cursor_touch_frame.notify = handle_touch_frame;
	wl_signal_add(&server->cursor->events.touch_frame, &server->cursor_touch_frame);

	server->request_cursor.notify = handle_request_cursor;
	wl_signal_add(&server->seat->events.request_set_cursor, &server->request_cursor);
	server->request_set_selection.notify = handle_request_set_selection;
	wl_signal_add(&server->seat->events.request_set_selection, &server->request_set_selection);

	server->power_long_timer = wl_event_loop_add_timer(
		server->event_loop, handle_power_long_press_timer, server);
	server->idle_timer = wl_event_loop_add_timer(
		server->event_loop, handle_idle_timeout, server);

	update_seat_capabilities(server);
	robot_input_notify_activity(server);
}

void robot_input_finish(struct robot_server *server) {
	if (server->power_long_timer) {
		wl_event_source_remove(server->power_long_timer);
		server->power_long_timer = NULL;
	}
	if (server->idle_timer) {
		wl_event_source_remove(server->idle_timer);
		server->idle_timer = NULL;
	}

	wl_list_remove(&server->new_input.link);
	wl_list_remove(&server->new_virtual_keyboard.link);
	if (server->idle_inhibit_mgr) wl_list_remove(&server->new_idle_inhibitor.link);
	if (server->pointer_constraints) wl_list_remove(&server->new_pointer_constraint.link);
	wl_list_remove(&server->cursor_motion.link);
	wl_list_remove(&server->cursor_motion_absolute.link);
	wl_list_remove(&server->cursor_button.link);
	wl_list_remove(&server->cursor_axis.link);
	wl_list_remove(&server->cursor_frame.link);
	wl_list_remove(&server->cursor_touch_down.link);
	wl_list_remove(&server->cursor_touch_up.link);
	wl_list_remove(&server->cursor_touch_motion.link);
	wl_list_remove(&server->cursor_touch_cancel.link);
	wl_list_remove(&server->cursor_touch_frame.link);
	wl_list_remove(&server->request_cursor.link);
	wl_list_remove(&server->request_set_selection.link);

	if (server->synthetic_keyboard) {
		wlr_keyboard_finish(server->synthetic_keyboard);
		free(server->synthetic_keyboard);
		server->synthetic_keyboard = NULL;
	}
	if (server->cursor_mgr) wlr_xcursor_manager_destroy(server->cursor_mgr);
	if (server->cursor) wlr_cursor_destroy(server->cursor);
	if (server->xkb_keymap) xkb_keymap_unref(server->xkb_keymap);
	if (server->xkb_ctx) xkb_context_unref(server->xkb_ctx);
}
