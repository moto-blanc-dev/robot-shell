#include "lwc.h"

#include <linux/input-event-codes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/interfaces/wlr_keyboard.h>

static const struct wlr_keyboard_impl synthetic_kb_impl = {
	.name = "robot-linux-compositor-keyboard",
};

static void restore_base_keymap(struct lwc_server *server) {
	if (!server) {
		return;
	}
	if (server->keymap_restore_timer) {
		wl_event_source_timer_update(server->keymap_restore_timer, 0);
	}
	if (server->using_temp_keymap) {
		server->using_temp_keymap = false;
		server->temp_keymap_has_base = false;
		if (server->keyboard_inited && server->xkb_keymap) {
			wlr_keyboard_set_keymap(&server->keyboard, server->xkb_keymap);
		}
	}
}

static int handle_keymap_restore_timer(void *data) {
	struct lwc_server *server = data;
	restore_base_keymap(server);
	return 0;
}

void lwc_input_init(struct lwc_server *server) {
	server->seat = wlr_seat_create(server->wl_display, "seat0");
	wlr_seat_set_capabilities(server->seat,
		WL_SEAT_CAPABILITY_POINTER |
		WL_SEAT_CAPABILITY_KEYBOARD |
		WL_SEAT_CAPABILITY_TOUCH);

	server->xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	if (server->xkb_ctx) {
		server->xkb_keymap = xkb_keymap_new_from_names(
			server->xkb_ctx, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
	}

	wlr_keyboard_init(&server->keyboard, &synthetic_kb_impl, "robot-linux-keyboard");
	server->keyboard_inited = true;
	if (server->xkb_keymap) {
		wlr_keyboard_set_keymap(&server->keyboard, server->xkb_keymap);
	}
	wlr_keyboard_set_repeat_info(&server->keyboard, 25, 400);
	wlr_seat_set_keyboard(server->seat, &server->keyboard);

	server->keymap_restore_timer = wl_event_loop_add_timer(
		server->event_loop, handle_keymap_restore_timer, server);
}

void lwc_input_finish(struct lwc_server *server) {
	if (server->keymap_restore_timer) {
		wl_event_source_remove(server->keymap_restore_timer);
		server->keymap_restore_timer = NULL;
	}
	server->using_temp_keymap = false;
	if (server->keyboard_inited) {
		wlr_keyboard_finish(&server->keyboard);
		server->keyboard_inited = false;
	}
	if (server->xkb_keymap) {
		xkb_keymap_unref(server->xkb_keymap);
		server->xkb_keymap = NULL;
	}
	if (server->xkb_ctx) {
		xkb_context_unref(server->xkb_ctx);
		server->xkb_ctx = NULL;
	}
}

void lwc_input_clear_surface(struct lwc_server *server, struct wlr_surface *surface) {
	if (!server || !surface) {
		return;
	}
	struct wlr_surface *root = wlr_surface_get_root_surface(surface);
	bool released_touch = false;
	uint32_t now_ms = (uint32_t)lwc_now_ms();
	for (size_t i = 0; i < LWC_MAX_TOUCH_POINTS; i++) {
		if (server->touch_points[i].active && server->touch_points[i].surface) {
			struct wlr_surface *pt_root =
				wlr_surface_get_root_surface(server->touch_points[i].surface);
			if (server->touch_points[i].surface == surface || pt_root == root) {
				int32_t tid = server->touch_points[i].touch_id;
				server->touch_points[i].active = false;
				server->touch_points[i].surface = NULL;
				wlr_seat_touch_notify_up(server->seat, now_ms, tid);
				released_touch = true;
			}
		}
	}
	if (released_touch) {
		wlr_seat_touch_notify_frame(server->seat);
	}
	if (server->pointer_surface) {
		struct wlr_surface *ptr_root = wlr_surface_get_root_surface(server->pointer_surface);
		if (server->pointer_surface == surface || ptr_root == root) {
			wlr_seat_pointer_notify_clear_focus(server->seat);
			server->pointer_surface = NULL;
			server->pointer_win_id = 0;
			server->pointer_popup_id = 0;
		}
	}
}

/* ============================================================================
 * Hit-Testing: Logical Target Coordinates -> Scene Surface Coordinates
 * ============================================================================ */

static bool hit_test_target(struct lwc_server *server, uint32_t win_id, uint32_t popup_id,
		double logical_x, double logical_y,
		struct wlr_surface **surface_out, double *sx_out, double *sy_out,
		struct lwc_window **win_out) {
	*surface_out = NULL;
	*sx_out = 0.0;
	*sy_out = 0.0;
	if (win_out) {
		*win_out = NULL;
	}

	struct wlr_scene_tree *tree = NULL;
	struct wlr_surface *fallback_surf = NULL;
	double coord_scale = 1.0;

	if (popup_id > 0) {
		struct lwc_popup *popup = lwc_popup_find_by_id(server, popup_id);
		if (!popup || !popup->mapped || !popup->scene_tree) {
			return false;
		}
		tree = popup->scene_tree;
		fallback_surf = lwc_popup_root_surface(popup);
		if (popup->is_xwayland) {
			coord_scale = popup->target.scale > 0.0
				? popup->target.scale : LINUX_WM_DEFAULT_SCALE;
		}
		if (win_out) {
			*win_out = popup->parent_win;
		}
	} else {
		struct lwc_window *win = lwc_window_find_by_id(server, win_id);
		if (!win || !win->mapped || !win->target.scene_tree) {
			return false;
		}
		tree = win->target.scene_tree;
		fallback_surf = lwc_window_root_surface(win);
		if (win->is_xwayland) {
			coord_scale = win->target.scale > 0.0
				? win->target.scale : LINUX_WM_DEFAULT_SCALE;
		}
		if (win_out) {
			*win_out = win;
		}
	}

	double tx = logical_x * coord_scale;
	double ty = logical_y * coord_scale;

	int rx = 0, ry = 0;
	if (wlr_scene_node_coords(&tree->node, &rx, &ry)) {
		double sx = 0.0, sy = 0.0;
		struct wlr_scene_node *node =
			wlr_scene_node_at(&tree->node, (double)rx + tx, (double)ry + ty, &sx, &sy);
		if (node && node->type == WLR_SCENE_NODE_BUFFER) {
			struct wlr_scene_buffer *sbuf = wlr_scene_buffer_from_node(node);
			struct wlr_scene_surface *ssurf = wlr_scene_surface_try_from_buffer(sbuf);
			if (ssurf && ssurf->surface) {
				*surface_out = ssurf->surface;
				*sx_out = sx;
				*sy_out = sy;
				return true;
			}
		}
	}

	if (fallback_surf) {
		if (tx < 0.0) tx = 0.0;
		if (ty < 0.0) ty = 0.0;
		if (fallback_surf->current.width > 0 && tx >= fallback_surf->current.width) {
			tx = (double)(fallback_surf->current.width - 1);
		}
		if (fallback_surf->current.height > 0 && ty >= fallback_surf->current.height) {
			ty = (double)(fallback_surf->current.height - 1);
		}
		*surface_out = fallback_surf;
		*sx_out = tx;
		*sy_out = ty;
		return true;
	}
	return false;
}

/* ============================================================================
 * Touch Injection
 * ============================================================================ */

static struct lwc_touch_point *find_touch_slot(struct lwc_server *server,
		int32_t touch_id, bool create) {
	struct lwc_touch_point *free_slot = NULL;
	for (size_t i = 0; i < LWC_MAX_TOUCH_POINTS; i++) {
		if (server->touch_points[i].active &&
				server->touch_points[i].touch_id == touch_id) {
			return &server->touch_points[i];
		}
		if (!server->touch_points[i].active && !free_slot) {
			free_slot = &server->touch_points[i];
		}
	}
	if (create && free_slot) {
		memset(free_slot, 0, sizeof(*free_slot));
		free_slot->active = true;
		free_slot->touch_id = touch_id;
		return free_slot;
	}
	return NULL;
}

void lwc_input_handle_touch(struct lwc_server *server, uint32_t win_id, uint32_t popup_id,
		const char *action, int32_t touch_id, double x, double y, uint32_t time_ms) {
	if (!server || !action || !action[0]) {
		return;
	}
	if (time_ms == 0) {
		time_ms = (uint32_t)lwc_now_ms();
	}

	if (strcmp(action, LINUX_WM_TOUCH_FRAME) == 0) {
		wlr_seat_touch_notify_frame(server->seat);
		return;
	}

	if (strcmp(action, LINUX_WM_TOUCH_CANCEL) == 0) {
		struct wlr_seat_client *cancelled[LWC_MAX_TOUCH_POINTS];
		size_t n_cancelled = 0;

		for (size_t i = 0; i < LWC_MAX_TOUCH_POINTS; i++) {
			struct lwc_touch_point *pt = &server->touch_points[i];
			if (!pt->active) {
				continue;
			}
			if (win_id != 0 && pt->win_id != win_id && pt->popup_id != popup_id) {
				continue;
			}
			if (pt->surface && pt->surface->resource) {
				struct wl_client *client = wl_resource_get_client(pt->surface->resource);
				struct wlr_seat_client *sc =
					wlr_seat_client_for_wl_client(server->seat, client);
				if (sc) {
					bool seen = false;
					for (size_t k = 0; k < n_cancelled; k++) {
						if (cancelled[k] == sc) {
							seen = true;
							break;
						}
					}
					if (!seen && n_cancelled < LWC_MAX_TOUCH_POINTS) {
						cancelled[n_cancelled++] = sc;
						wlr_seat_touch_notify_cancel(server->seat, sc);
					}
				}
			}
			pt->active = false;
			pt->surface = NULL;
		}
		return;
	}

	if (strcmp(action, LINUX_WM_TOUCH_UP) == 0) {
		struct lwc_touch_point *pt = find_touch_slot(server, touch_id, false);
		if (pt) {
			pt->active = false;
			pt->surface = NULL;
			wlr_seat_touch_notify_up(server->seat, time_ms, touch_id);
		}
		return;
	}

	if (strcmp(action, LINUX_WM_TOUCH_DOWN) == 0) {
		struct wlr_surface *surf = NULL;
		double sx = 0.0, sy = 0.0;
		struct lwc_window *win = NULL;
		if (!hit_test_target(server, win_id, popup_id, x, y, &surf, &sx, &sy, &win)) {
			return;
		}
		if (win && win->is_xwayland) {
			lwc_xwayland_raise_window(win);
		}
		if (win && popup_id == 0 && server->focused_window != win) {
			lwc_window_set_focus(server, win, true);
		}
		struct lwc_touch_point *pt = find_touch_slot(server, touch_id, true);
		if (pt) {
			pt->win_id = win_id;
			pt->popup_id = popup_id;
			pt->surface = surf;
			pt->last_sx = sx;
			pt->last_sy = sy;
		}
		wlr_seat_touch_notify_down(server->seat, surf, time_ms, touch_id, sx, sy);
		return;
	}

	if (strcmp(action, LINUX_WM_TOUCH_MOTION) == 0) {
		struct lwc_touch_point *pt = find_touch_slot(server, touch_id, false);
		if (!pt || !pt->surface) {
			return;
		}
		struct wlr_surface *hit = NULL;
		double sx = 0.0, sy = 0.0;
		struct lwc_window *win = NULL;
		if (hit_test_target(server, pt->win_id, pt->popup_id, x, y, &hit, &sx, &sy, &win) &&
				hit == pt->surface) {
			pt->last_sx = sx;
			pt->last_sy = sy;
		} else {
			double scale = (win && win->is_xwayland && win->target.scale > 0.0)
				? win->target.scale : 1.0;
			pt->last_sx = x * scale;
			pt->last_sy = y * scale;
		}
		wlr_seat_touch_notify_motion(server->seat, time_ms, touch_id,
			pt->last_sx, pt->last_sy);
	}
}

/* ============================================================================
 * Pointer Injection
 * ============================================================================ */

void lwc_input_handle_pointer(struct lwc_server *server, uint32_t win_id, uint32_t popup_id,
		const char *action, bool has_coords, double x, double y, uint32_t button, bool pressed,
		const char *axis, double axis_value, int32_t axis_discrete, uint32_t time_ms) {
	if (!server || !action || !action[0]) {
		return;
	}
	if (time_ms == 0) {
		time_ms = (uint32_t)lwc_now_ms();
	}

	if (strcmp(action, LINUX_WM_PTR_FRAME) == 0) {
		wlr_seat_pointer_notify_frame(server->seat);
		return;
	}

	if (strcmp(action, LINUX_WM_PTR_LEAVE) == 0) {
		wlr_seat_pointer_notify_clear_focus(server->seat);
		server->pointer_surface = NULL;
		server->pointer_win_id = 0;
		server->pointer_popup_id = 0;
		return;
	}

	struct wlr_surface *surf = NULL;
	double sx = 0.0, sy = 0.0;
	struct lwc_window *win = NULL;

	if (strcmp(action, LINUX_WM_PTR_ENTER) == 0 || strcmp(action, LINUX_WM_PTR_MOTION) == 0) {
		if (!hit_test_target(server, win_id, popup_id, x, y, &surf, &sx, &sy, &win)) {
			return;
		}
		if (win && win->is_xwayland) {
			lwc_xwayland_raise_window(win);
		}
		server->pointer_surface = surf;
		server->pointer_win_id = win_id;
		server->pointer_popup_id = popup_id;
		wlr_seat_pointer_notify_enter(server->seat, surf, sx, sy);
		if (strcmp(action, LINUX_WM_PTR_MOTION) == 0) {
			wlr_seat_pointer_notify_motion(server->seat, time_ms, sx, sy);
		}
		return;
	}

	if (strcmp(action, LINUX_WM_PTR_BUTTON) == 0) {
		if (has_coords &&
				hit_test_target(server, win_id, popup_id, x, y, &surf, &sx, &sy, &win)) {
			if (win && win->is_xwayland) {
				lwc_xwayland_raise_window(win);
			}
			if (pressed && win && popup_id == 0 && server->focused_window != win) {
				lwc_window_set_focus(server, win, true);
			}
			server->pointer_surface = surf;
			server->pointer_win_id = win_id;
			server->pointer_popup_id = popup_id;
			wlr_seat_pointer_notify_enter(server->seat, surf, sx, sy);
			wlr_seat_pointer_notify_motion(server->seat, time_ms, sx, sy);
		} else if (!has_coords && pressed && win_id > 0 && popup_id == 0) {
			win = lwc_window_find_by_id(server, win_id);
			if (win && win->mapped) {
				if (win->is_xwayland) {
					lwc_xwayland_raise_window(win);
				}
				if (server->focused_window != win) {
					lwc_window_set_focus(server, win, true);
				}
			}
		}
		wlr_seat_pointer_notify_button(server->seat, time_ms, button,
			pressed ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
		return;
	}

	if (strcmp(action, LINUX_WM_PTR_AXIS) == 0) {
		if (has_coords) {
			if (hit_test_target(server, win_id, popup_id, x, y, &surf, &sx, &sy, &win)) {
				if (win && win->is_xwayland) {
					lwc_xwayland_raise_window(win);
				}
				server->pointer_surface = surf;
				server->pointer_win_id = win_id;
				server->pointer_popup_id = popup_id;
				wlr_seat_pointer_notify_enter(server->seat, surf, sx, sy);
				wlr_seat_pointer_notify_motion(server->seat, time_ms, sx, sy);
			}
		} else if (!server->pointer_surface ||
				server->pointer_win_id != win_id ||
				server->pointer_popup_id != popup_id) {
			/* No prior pointer focus on this target: enter center instead of (0,0) */
			struct lwc_target *tgt = lwc_find_target(server, win_id, popup_id);
			double cx = (tgt && tgt->logical_w > 0) ? (double)tgt->logical_w * 0.5 : 1.0;
			double cy = (tgt && tgt->logical_h > 0) ? (double)tgt->logical_h * 0.5 : 1.0;
			if (hit_test_target(server, win_id, popup_id, cx, cy, &surf, &sx, &sy, &win)) {
				server->pointer_surface = surf;
				server->pointer_win_id = win_id;
				server->pointer_popup_id = popup_id;
				wlr_seat_pointer_notify_enter(server->seat, surf, sx, sy);
			}
		}
		enum wl_pointer_axis orient = (axis && strcmp(axis, LINUX_WM_AXIS_HORIZONTAL) == 0)
			? WL_POINTER_AXIS_HORIZONTAL_SCROLL
			: WL_POINTER_AXIS_VERTICAL_SCROLL;
		enum wl_pointer_axis_source src = (axis_discrete != 0)
			? WL_POINTER_AXIS_SOURCE_WHEEL
			: WL_POINTER_AXIS_SOURCE_FINGER;
		int32_t v120 = axis_discrete * 120;
		wlr_seat_pointer_notify_axis(server->seat, time_ms, orient,
			axis_value, v120, src, WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL);
	}
}

/* ============================================================================
 * Keyboard Injection & Non-IME Unicode Fallback (for XWayland / Terminals)
 * ============================================================================ */

void lwc_input_handle_key(struct lwc_server *server, uint32_t win_id,
		uint32_t keycode, bool pressed, int32_t mods_depressed, uint32_t mods_latched,
		uint32_t mods_locked, uint32_t group, uint32_t time_ms) {
	if (!server || keycode == 0) {
		return;
	}
	if (time_ms == 0) {
		time_ms = (uint32_t)lwc_now_ms();
	}

	struct lwc_window *win = win_id > 0
		? lwc_window_find_by_id(server, win_id)
		: server->focused_window;

	if (keycode == KEY_BACK) {
		if (pressed) {
			struct lwc_popup *popup;
			wl_list_for_each(popup, &server->popups, link) {
				if (popup->mapped && (!win || popup->parent_win == win)) {
					server->back_swallowed_by_popup = true;
					lwc_popup_dismiss(popup);
					return;
				}
			}
			server->back_swallowed_by_popup = false;
		} else if (server->back_swallowed_by_popup) {
			server->back_swallowed_by_popup = false;
			return;
		}
	}

	if (win && win->mapped && server->focused_window != win) {
		lwc_window_set_focus(server, win, true);
	}

	wlr_seat_set_keyboard(server->seat, &server->keyboard);
	if (server->using_temp_keymap && !server->temp_keymap_has_base) {
		restore_base_keymap(server);
	}

	if (mods_depressed >= 0) {
		wlr_keyboard_notify_modifiers(&server->keyboard,
			(uint32_t)mods_depressed, mods_latched, mods_locked, group);
		wlr_seat_keyboard_notify_modifiers(server->seat, &server->keyboard.modifiers);
	}

	wlr_seat_keyboard_notify_key(server->seat, time_ms, keycode,
		pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);

	if (mods_depressed < 0 && server->keyboard.xkb_state) {
		enum xkb_state_component comp = xkb_state_update_key(
			server->keyboard.xkb_state, keycode + 8,
			pressed ? XKB_KEY_DOWN : XKB_KEY_UP);
		if (comp & (XKB_STATE_MODS_DEPRESSED | XKB_STATE_MODS_LATCHED |
				XKB_STATE_MODS_LOCKED | XKB_STATE_LAYOUT_EFFECTIVE)) {
			uint32_t dep = xkb_state_serialize_mods(
				server->keyboard.xkb_state, XKB_STATE_MODS_DEPRESSED);
			uint32_t lat = xkb_state_serialize_mods(
				server->keyboard.xkb_state, XKB_STATE_MODS_LATCHED);
			uint32_t lck = xkb_state_serialize_mods(
				server->keyboard.xkb_state, XKB_STATE_MODS_LOCKED);
			uint32_t grp = xkb_state_serialize_layout(
				server->keyboard.xkb_state, XKB_STATE_LAYOUT_EFFECTIVE);
			wlr_keyboard_notify_modifiers(&server->keyboard, dep, lat, lck, grp);
			wlr_seat_keyboard_notify_modifiers(server->seat, &server->keyboard.modifiers);
		}
	}
}

static bool ascii_to_evdev(uint32_t cp, uint32_t *keycode, bool *shift) {
	*shift = false;
	if (cp >= 'a' && cp <= 'z') {
		static const uint32_t map[26] = {
			KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H, KEY_I,
			KEY_J, KEY_K, KEY_L, KEY_M, KEY_N, KEY_O, KEY_P, KEY_Q, KEY_R,
			KEY_S, KEY_T, KEY_U, KEY_V, KEY_W, KEY_X, KEY_Y, KEY_Z,
		};
		*keycode = map[cp - 'a'];
		return true;
	}
	if (cp >= 'A' && cp <= 'Z') {
		*shift = true;
		return ascii_to_evdev(cp - 'A' + 'a', keycode, &(bool){false});
	}
	if (cp >= '1' && cp <= '9') {
		*keycode = KEY_1 + (cp - '1');
		return true;
	}
	switch (cp) {
	case '0': *keycode = KEY_0; return true;
	case ' ': *keycode = KEY_SPACE; return true;
	case '\n': case '\r': *keycode = KEY_ENTER; return true;
	case '\t': *keycode = KEY_TAB; return true;
	case '-': *keycode = KEY_MINUS; return true;
	case '=': *keycode = KEY_EQUAL; return true;
	case '[': *keycode = KEY_LEFTBRACE; return true;
	case ']': *keycode = KEY_RIGHTBRACE; return true;
	case '\\': *keycode = KEY_BACKSLASH; return true;
	case ';': *keycode = KEY_SEMICOLON; return true;
	case '\'': *keycode = KEY_APOSTROPHE; return true;
	case '`': *keycode = KEY_GRAVE; return true;
	case ',': *keycode = KEY_COMMA; return true;
	case '.': *keycode = KEY_DOT; return true;
	case '/': *keycode = KEY_SLASH; return true;
	case '!': *keycode = KEY_1; *shift = true; return true;
	case '@': *keycode = KEY_2; *shift = true; return true;
	case '#': *keycode = KEY_3; *shift = true; return true;
	case '$': *keycode = KEY_4; *shift = true; return true;
	case '%': *keycode = KEY_5; *shift = true; return true;
	case '^': *keycode = KEY_6; *shift = true; return true;
	case '&': *keycode = KEY_7; *shift = true; return true;
	case '*': *keycode = KEY_8; *shift = true; return true;
	case '(': *keycode = KEY_9; *shift = true; return true;
	case ')': *keycode = KEY_0; *shift = true; return true;
	case '_': *keycode = KEY_MINUS; *shift = true; return true;
	case '+': *keycode = KEY_EQUAL; *shift = true; return true;
	case '{': *keycode = KEY_LEFTBRACE; *shift = true; return true;
	case '}': *keycode = KEY_RIGHTBRACE; *shift = true; return true;
	case '|': *keycode = KEY_BACKSLASH; *shift = true; return true;
	case ':': *keycode = KEY_SEMICOLON; *shift = true; return true;
	case '"': *keycode = KEY_APOSTROPHE; *shift = true; return true;
	case '~': *keycode = KEY_GRAVE; *shift = true; return true;
	case '<': *keycode = KEY_COMMA; *shift = true; return true;
	case '>': *keycode = KEY_DOT; *shift = true; return true;
	case '?': *keycode = KEY_SLASH; *shift = true; return true;
	default: return false;
	}
}

static size_t decode_utf8(const char *s, uint32_t *out_cp) {
	const uint8_t *p = (const uint8_t *)s;
	if (!p[0]) return 0;
	if (p[0] < 0x80) {
		*out_cp = p[0];
		return 1;
	}
	if ((p[0] & 0xE0) == 0xC0 && (p[1] & 0xC0) == 0x80) {
		*out_cp = ((uint32_t)(p[0] & 0x1F) << 6) | (uint32_t)(p[1] & 0x3F);
		return 2;
	}
	if ((p[0] & 0xF0) == 0xE0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
		*out_cp = ((uint32_t)(p[0] & 0x0F) << 12) |
			((uint32_t)(p[1] & 0x3F) << 6) | (uint32_t)(p[2] & 0x3F);
		return 3;
	}
	if ((p[0] & 0xF8) == 0xF0 && (p[1] & 0xC0) == 0x80 &&
			(p[2] & 0xC0) == 0x80 && (p[3] & 0xC0) == 0x80) {
		*out_cp = ((uint32_t)(p[0] & 0x07) << 18) |
			((uint32_t)(p[1] & 0x3F) << 12) |
			((uint32_t)(p[2] & 0x3F) << 6) | (uint32_t)(p[3] & 0x3F);
		return 4;
	}
	*out_cp = 0xFFFD;
	return 1;
}

static void inject_unicode_batch_xkb(struct lwc_server *server,
		const uint32_t *cps, size_t count) {
	if (!server->xkb_ctx || count == 0) {
		return;
	}
	/*
	 * Extend the standard evdev+us keymap with Unicode keysyms on keycodes 248..255
	 * (evdev 240..247) so normal ASCII/control keys continue working seamlessly while
	 * keymap restoration is deferred (~80ms) for XWayland XKB synchronization.
	 */
	char km_str[2560];
	int pos = snprintf(km_str, sizeof(km_str),
		"xkb_keymap {\n"
		"  xkb_keycodes { include \"evdev\"\n");
	for (size_t i = 0; i < count; i++) {
		pos += snprintf(km_str + pos, sizeof(km_str) - (size_t)pos,
			"    <LWCU%zu> = %zu;\n", i, 248 + i);
	}
	pos += snprintf(km_str + pos, sizeof(km_str) - (size_t)pos,
		"  };\n"
		"  xkb_types { include \"complete\" };\n"
		"  xkb_compatibility { include \"complete\" };\n"
		"  xkb_symbols { include \"pc+us+inet(evdev)\"\n");
	for (size_t i = 0; i < count; i++) {
		pos += snprintf(km_str + pos, sizeof(km_str) - (size_t)pos,
			"    key <LWCU%zu> { [ U%04X ] };\n", i, cps[i]);
	}
	snprintf(km_str + pos, sizeof(km_str) - (size_t)pos,
		"  };\n"
		"};\n");

	bool has_base = true;
	struct xkb_keymap *tmp = xkb_keymap_new_from_string(
		server->xkb_ctx, km_str, XKB_KEYMAP_FORMAT_TEXT_V1,
		XKB_KEYMAP_COMPILE_NO_FLAGS);
	if (!tmp) {
		has_base = false;
		/* Minimal standalone fallback if system XKB rules are unavailable */
		pos = snprintf(km_str, sizeof(km_str),
			"xkb_keymap {\n"
			"  xkb_keycodes { minimum = 8; maximum = 255;\n");
		for (size_t i = 0; i < count; i++) {
			pos += snprintf(km_str + pos, sizeof(km_str) - (size_t)pos,
				"    <LWCU%zu> = %zu;\n", i, 248 + i);
		}
		pos += snprintf(km_str + pos, sizeof(km_str) - (size_t)pos,
			"  };\n"
			"  xkb_types { include \"complete\" };\n"
			"  xkb_compatibility { include \"complete\" };\n"
			"  xkb_symbols {\n");
		for (size_t i = 0; i < count; i++) {
			pos += snprintf(km_str + pos, sizeof(km_str) - (size_t)pos,
				"    key <LWCU%zu> { [ U%04X ] };\n", i, cps[i]);
		}
		snprintf(km_str + pos, sizeof(km_str) - (size_t)pos,
			"  };\n"
			"};\n");
		tmp = xkb_keymap_new_from_string(
			server->xkb_ctx, km_str, XKB_KEYMAP_FORMAT_TEXT_V1,
			XKB_KEYMAP_COMPILE_NO_FLAGS);
		if (!tmp) {
			wlr_log(WLR_ERROR, "Failed to compile temporary Unicode XKB keymap");
			return;
		}
	}

	uint32_t t = (uint32_t)lwc_now_ms();
	wlr_seat_set_keyboard(server->seat, &server->keyboard);
	wlr_keyboard_set_keymap(&server->keyboard, tmp);
	server->using_temp_keymap = true;
	server->temp_keymap_has_base = has_base;
	wlr_keyboard_notify_modifiers(&server->keyboard, 0, 0, 0, 0);
	wlr_seat_keyboard_notify_modifiers(server->seat, &server->keyboard.modifiers);

	for (size_t i = 0; i < count; i++) {
		uint32_t evdev = (uint32_t)(240 + i);
		wlr_seat_keyboard_notify_key(server->seat, t, evdev, WL_KEYBOARD_KEY_STATE_PRESSED);
		wlr_seat_keyboard_notify_key(server->seat, t, evdev, WL_KEYBOARD_KEY_STATE_RELEASED);
	}
	wl_display_flush_clients(server->wl_display);

	if (server->keymap_restore_timer) {
		wl_event_source_timer_update(server->keymap_restore_timer, 80);
	} else {
		restore_base_keymap(server);
	}
	xkb_keymap_unref(tmp);
}

void lwc_input_inject_text_fallback(struct lwc_server *server, const char *utf8) {
	if (!server || !utf8 || !utf8[0] || !server->focused_surface) {
		return;
	}
	uint32_t t = (uint32_t)lwc_now_ms();
	wlr_seat_set_keyboard(server->seat, &server->keyboard);

	uint32_t unicode_batch[8];
	size_t batch_len = 0;

	const char *p = utf8;
	while (*p) {
		uint32_t cp = 0;
		size_t adv = decode_utf8(p, &cp);
		if (adv == 0) {
			break;
		}
		p += adv;

		uint32_t kc = 0;
		bool need_shift = false;
		if (ascii_to_evdev(cp, &kc, &need_shift)) {
			if (batch_len > 0) {
				inject_unicode_batch_xkb(server, unicode_batch, batch_len);
				batch_len = 0;
			}
			if (server->using_temp_keymap && !server->temp_keymap_has_base) {
				restore_base_keymap(server);
			}
			uint32_t mods = need_shift ? LINUX_WM_MOD_SHIFT : 0;
			wlr_keyboard_notify_modifiers(&server->keyboard, mods, 0, 0, 0);
			wlr_seat_keyboard_notify_modifiers(server->seat, &server->keyboard.modifiers);
			wlr_seat_keyboard_notify_key(server->seat, t, kc, WL_KEYBOARD_KEY_STATE_PRESSED);
			wlr_seat_keyboard_notify_key(server->seat, t, kc, WL_KEYBOARD_KEY_STATE_RELEASED);
			if (need_shift) {
				wlr_keyboard_notify_modifiers(&server->keyboard, 0, 0, 0, 0);
				wlr_seat_keyboard_notify_modifiers(server->seat, &server->keyboard.modifiers);
			}
		} else if (cp >= 0x20 && cp <= 0x10FFFF) {
			unicode_batch[batch_len++] = cp;
			if (batch_len == 8) {
				inject_unicode_batch_xkb(server, unicode_batch, batch_len);
				batch_len = 0;
			}
		}
	}

	if (batch_len > 0) {
		inject_unicode_batch_xkb(server, unicode_batch, batch_len);
	}
}

void lwc_input_inject_backspace_delete(struct lwc_server *server,
		uint32_t before_chars, uint32_t after_chars) {
	if (!server || !server->focused_surface) {
		return;
	}
	if (before_chars > 64) before_chars = 64;
	if (after_chars > 64) after_chars = 64;

	uint32_t t = (uint32_t)lwc_now_ms();
	wlr_seat_set_keyboard(server->seat, &server->keyboard);
	if (server->using_temp_keymap && !server->temp_keymap_has_base) {
		restore_base_keymap(server);
	}
	wlr_keyboard_notify_modifiers(&server->keyboard, 0, 0, 0, 0);
	wlr_seat_keyboard_notify_modifiers(server->seat, &server->keyboard.modifiers);

	for (uint32_t i = 0; i < before_chars; i++) {
		wlr_seat_keyboard_notify_key(server->seat, t, KEY_BACKSPACE, WL_KEYBOARD_KEY_STATE_PRESSED);
		wlr_seat_keyboard_notify_key(server->seat, t, KEY_BACKSPACE, WL_KEYBOARD_KEY_STATE_RELEASED);
	}
	for (uint32_t i = 0; i < after_chars; i++) {
		wlr_seat_keyboard_notify_key(server->seat, t, KEY_DELETE, WL_KEYBOARD_KEY_STATE_PRESSED);
		wlr_seat_keyboard_notify_key(server->seat, t, KEY_DELETE, WL_KEYBOARD_KEY_STATE_RELEASED);
	}
}
