#include "lwc.h"
#include "text-input-unstable-v1-protocol.h"

#include <linux/input-event-codes.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * Shared Helpers
 * ============================================================================ */

static uint32_t win_id_for_surface(struct lwc_server *server, struct wlr_surface *surface) {
	if (surface) {
		struct lwc_window *win = lwc_window_from_surface(server, surface);
		if (win) {
			return win->id;
		}
	}
	return server->focused_window ? server->focused_window->id : 0;
}

static uint32_t win_id_for_ti(struct lwc_server *server, struct wlr_text_input_v3 *ti) {
	return win_id_for_surface(server, ti ? ti->focused_surface : NULL);
}

static void emit_ime_disabled(struct lwc_server *server, uint32_t win_id) {
	if (!server->ime_enabled_reported) {
		return;
	}
	server->ime_enabled_reported = false;
	server->ime_win_id_reported = 0;
	lwc_ipc_send_ime_state(server, win_id, false, false, 0, 0, 0, 0, 0, 0, "", 0, 0);
}

static void send_enter_key(struct lwc_server *server, uint32_t win_id) {
	uint32_t t = (uint32_t)lwc_now_ms();
	lwc_input_handle_key(server, win_id, KEY_ENTER, true, 0, 0, 0, 0, t);
	lwc_input_handle_key(server, win_id, KEY_ENTER, false, 0, 0, 0, 0, t);
}

static void ti_v1_deactivate_internal(struct lwc_server *server,
	struct lwc_text_input_v1 *lti, bool emit_disable);

/* ============================================================================
 * zwp_text_input_v3
 * ============================================================================ */

static void emit_ime_state_for_ti(struct lwc_server *server,
		struct lwc_text_input *lti, bool force_show) {
	if (!lti || !lti->ti) {
		return;
	}
	struct wlr_text_input_v3 *ti = lti->ti;
	uint32_t win_id = win_id_for_ti(server, ti);
	bool enabled = ti->current_enabled;
	bool was_reported = server->ime_enabled_reported;
	uint32_t prev_win_id = server->ime_win_id_reported;

	bool show_keyboard = enabled && (force_show || !was_reported || prev_win_id != win_id);

	server->ime_enabled_reported = enabled;
	server->ime_win_id_reported = enabled ? win_id : 0;

	lwc_ipc_send_ime_state(server, win_id, enabled, show_keyboard,
		ti->current.content_type.hint,
		ti->current.content_type.purpose,
		ti->current.cursor_rectangle.x,
		ti->current.cursor_rectangle.y,
		ti->current.cursor_rectangle.width,
		ti->current.cursor_rectangle.height,
		ti->current.surrounding.text ? ti->current.surrounding.text : "",
		ti->current.surrounding.cursor,
		ti->current.surrounding.anchor);
}

static void handle_ti_enable(struct wl_listener *listener, void *data) {
	struct lwc_text_input *lti = wl_container_of(listener, lti, enable);
	struct lwc_server *server = lti->server;
	(void)data;

	if (lti->ti->focused_surface == server->focused_surface && server->focused_surface) {
		if (server->active_text_input_v1) {
			ti_v1_deactivate_internal(server, server->active_text_input_v1, false);
		}
		server->active_text_input = lti;
		lti->last_emitted_serial = lti->ti->current_serial;
		lti->has_emitted_serial = true;
		emit_ime_state_for_ti(server, lti, true);
	}
}

static void handle_ti_commit(struct wl_listener *listener, void *data) {
	struct lwc_text_input *lti = wl_container_of(listener, lti, commit);
	struct lwc_server *server = lti->server;
	(void)data;

	if (lti->ti->focused_surface != server->focused_surface || !server->focused_surface) {
		return;
	}
	if (lti->ti->current_enabled) {
		if (server->active_text_input_v1) {
			ti_v1_deactivate_internal(server, server->active_text_input_v1, false);
		}
		/* Avoid duplicate ime_state for the same commit already handled by handle_ti_enable */
		if (lti->has_emitted_serial &&
				lti->last_emitted_serial == lti->ti->current_serial &&
				server->active_text_input == lti) {
			return;
		}
		server->active_text_input = lti;
		lti->last_emitted_serial = lti->ti->current_serial;
		lti->has_emitted_serial = true;
		emit_ime_state_for_ti(server, lti, false);
	} else if (server->active_text_input == lti) {
		uint32_t wid = win_id_for_ti(server, lti->ti);
		server->active_text_input = NULL;
		lti->has_emitted_serial = false;
		emit_ime_disabled(server, wid);
	}
}

static void handle_ti_disable(struct wl_listener *listener, void *data) {
	struct lwc_text_input *lti = wl_container_of(listener, lti, disable);
	struct lwc_server *server = lti->server;
	(void)data;

	lti->has_emitted_serial = false;
	if (server->active_text_input == lti) {
		uint32_t wid = win_id_for_ti(server, lti->ti);
		server->active_text_input = NULL;
		emit_ime_disabled(server, wid);
	}
}

static void handle_ti_destroy(struct wl_listener *listener, void *data) {
	struct lwc_text_input *lti = wl_container_of(listener, lti, destroy);
	struct lwc_server *server = lti->server;
	(void)data;

	if (server->active_text_input == lti) {
		uint32_t wid = server->ime_win_id_reported;
		server->active_text_input = NULL;
		emit_ime_disabled(server, wid);
	}
	wl_list_remove(&lti->enable.link);
	wl_list_remove(&lti->commit.link);
	wl_list_remove(&lti->disable.link);
	wl_list_remove(&lti->destroy.link);
	wl_list_remove(&lti->link);
	free(lti);
}

static void handle_new_text_input(struct wl_listener *listener, void *data) {
	struct lwc_server *server = wl_container_of(listener, server, new_text_input);
	struct wlr_text_input_v3 *ti = data;

	struct lwc_text_input *lti = calloc(1, sizeof(*lti));
	if (!lti) {
		return;
	}
	lti->server = server;
	lti->ti = ti;

	lti->enable.notify = handle_ti_enable;
	wl_signal_add(&ti->events.enable, &lti->enable);
	lti->commit.notify = handle_ti_commit;
	wl_signal_add(&ti->events.commit, &lti->commit);
	lti->disable.notify = handle_ti_disable;
	wl_signal_add(&ti->events.disable, &lti->disable);
	lti->destroy.notify = handle_ti_destroy;
	wl_signal_add(&ti->events.destroy, &lti->destroy);
	wl_list_insert(&server->text_inputs, &lti->link);

	/* If this client's surface already has keyboard focus, immediately enter it */
	if (server->focused_surface && server->focused_surface->resource && ti->resource &&
			wl_resource_get_client(ti->resource) ==
				wl_resource_get_client(server->focused_surface->resource)) {
		wlr_text_input_v3_send_enter(ti, server->focused_surface);
	}
}

static void commit_ti_v3_segment(struct wlr_text_input_v3 *ti, const char *seg, size_t len) {
	char stack_buf[512];
	char *buf = stack_buf;
	if (len >= sizeof(stack_buf)) {
		buf = malloc(len + 1);
		if (!buf) {
			return;
		}
	}
	memcpy(buf, seg, len);
	buf[len] = '\0';
	wlr_text_input_v3_send_preedit_string(ti, NULL, 0, 0);
	wlr_text_input_v3_send_commit_string(ti, buf);
	wlr_text_input_v3_send_done(ti);
	if (buf != stack_buf) {
		free(buf);
	}
}

static bool ti_v3_can_delete_surrounding(const struct wlr_text_input_v3 *ti,
		uint32_t before_bytes, uint32_t after_bytes) {
	if (!ti || !ti->current_enabled) {
		return false;
	}
	if (ti->current.content_type.purpose == LINUX_WM_IME_PURPOSE_TERMINAL) {
		return false;
	}
	if ((ti->active_features & WLR_TEXT_INPUT_V3_FEATURE_SURROUNDING_TEXT) == 0) {
		return false;
	}
	const char *surr = ti->current.surrounding.text;
	if (!surr || !surr[0]) {
		return false;
	}
	if (ti->current.surrounding.cursor != ti->current.surrounding.anchor) {
		/* Active selection (e.g. URL bar autocomplete): let KEY_BACKSPACE clear it */
		return false;
	}
	size_t len = strlen(surr);
	uint32_t cur = ti->current.surrounding.cursor;
	if (cur > len || before_bytes > cur || after_bytes > len - cur) {
		return false;
	}
	return true;
}

/* ============================================================================
 * zwp_text_input_v1 (Chromium / Electron / legacy Wayland IME compatibility)
 * ============================================================================ */

static uint32_t ti_v1_map_purpose(uint32_t p) {
	switch (p) {
	case ZWP_TEXT_INPUT_V1_CONTENT_PURPOSE_NORMAL:   return LINUX_WM_IME_PURPOSE_NORMAL;
	case ZWP_TEXT_INPUT_V1_CONTENT_PURPOSE_ALPHA:    return LINUX_WM_IME_PURPOSE_ALPHA;
	case ZWP_TEXT_INPUT_V1_CONTENT_PURPOSE_DIGITS:   return LINUX_WM_IME_PURPOSE_DIGITS;
	case ZWP_TEXT_INPUT_V1_CONTENT_PURPOSE_NUMBER:   return LINUX_WM_IME_PURPOSE_NUMBER;
	case ZWP_TEXT_INPUT_V1_CONTENT_PURPOSE_PHONE:    return LINUX_WM_IME_PURPOSE_PHONE;
	case ZWP_TEXT_INPUT_V1_CONTENT_PURPOSE_URL:      return LINUX_WM_IME_PURPOSE_URL;
	case ZWP_TEXT_INPUT_V1_CONTENT_PURPOSE_EMAIL:    return LINUX_WM_IME_PURPOSE_EMAIL;
	case ZWP_TEXT_INPUT_V1_CONTENT_PURPOSE_NAME:     return LINUX_WM_IME_PURPOSE_NAME;
	case ZWP_TEXT_INPUT_V1_CONTENT_PURPOSE_PASSWORD: return LINUX_WM_IME_PURPOSE_PASSWORD;
	case ZWP_TEXT_INPUT_V1_CONTENT_PURPOSE_DATE:     return LINUX_WM_IME_PURPOSE_DATE;
	case ZWP_TEXT_INPUT_V1_CONTENT_PURPOSE_TIME:     return LINUX_WM_IME_PURPOSE_TIME;
	case ZWP_TEXT_INPUT_V1_CONTENT_PURPOSE_DATETIME: return LINUX_WM_IME_PURPOSE_DATETIME;
	case ZWP_TEXT_INPUT_V1_CONTENT_PURPOSE_TERMINAL: return LINUX_WM_IME_PURPOSE_TERMINAL;
	default:                                         return LINUX_WM_IME_PURPOSE_NORMAL;
	}
}

static bool ti_v1_surface_matches_focused(struct lwc_server *server,
		struct wlr_surface *surf) {
	if (!server || !surf || !server->focused_surface) {
		return false;
	}
	if (surf == server->focused_surface) {
		return true;
	}
	struct lwc_window *win = lwc_window_from_surface(server, surf);
	if (win) {
		return win == server->focused_window;
	}
	return surf->resource && server->focused_surface->resource &&
		wl_resource_get_client(surf->resource) ==
			wl_resource_get_client(server->focused_surface->resource);
}

static void send_ti_v1_modifiers_map(struct wl_resource *res) {
	static const char mods[] = "Shift\0Control\0Mod1\0Mod4\0";
	struct wl_array arr;
	wl_array_init(&arr);
	void *dst = wl_array_add(&arr, sizeof(mods) - 1);
	if (dst) {
		memcpy(dst, mods, sizeof(mods) - 1);
		zwp_text_input_v1_send_modifiers_map(res, &arr);
	}
	wl_array_release(&arr);
}

static void emit_ime_state_for_ti_v1(struct lwc_server *server,
		struct lwc_text_input_v1 *lti, bool force_show) {
	if (!lti || !lti->active || lti->panel_hidden) {
		return;
	}
	uint32_t win_id = win_id_for_surface(server, lti->surface);
	bool was_reported = server->ime_enabled_reported;
	uint32_t prev_win_id = server->ime_win_id_reported;
	bool show_keyboard = force_show || !was_reported || prev_win_id != win_id;

	server->ime_enabled_reported = true;
	server->ime_win_id_reported = win_id;

	lwc_ipc_send_ime_state(server, win_id, true, show_keyboard,
		lti->content_hint,
		lti->content_purpose,
		lti->cursor_x,
		lti->cursor_y,
		lti->cursor_w,
		lti->cursor_h,
		lti->surrounding_text ? lti->surrounding_text : "",
		lti->surrounding_cursor,
		lti->surrounding_anchor);
}

static void handle_ti_v1_surface_destroy(struct wl_listener *listener, void *data) {
	struct lwc_text_input_v1 *lti = wl_container_of(listener, lti, surface_destroy);
	struct lwc_server *server = lti->server;
	(void)data;

	ti_v1_deactivate_internal(server, lti, true);
}

static void ti_v1_set_surface(struct lwc_text_input_v1 *lti, struct wlr_surface *surf) {
	if (lti->surface == surf) {
		return;
	}
	if (lti->surface_listening) {
		wl_list_remove(&lti->surface_destroy.link);
		lti->surface_listening = false;
	}
	lti->surface = surf;
	if (surf) {
		lti->surface_destroy.notify = handle_ti_v1_surface_destroy;
		wl_signal_add(&surf->events.destroy, &lti->surface_destroy);
		lti->surface_listening = true;
	}
}

static void ti_v1_deactivate_internal(struct lwc_server *server,
		struct lwc_text_input_v1 *lti, bool emit_disable) {
	if (!lti) {
		return;
	}
	uint32_t wid = win_id_for_surface(server, lti->surface);
	bool was_active = lti->active;
	bool was_panel_hidden = lti->panel_hidden;

	lti->active = false;
	lti->pending_activate = false;
	lti->panel_hidden = false;
	ti_v1_set_surface(lti, NULL);

	if (was_active && lti->resource) {
		if (!was_panel_hidden) {
			zwp_text_input_v1_send_input_panel_state(lti->resource, 0);
		}
		zwp_text_input_v1_send_leave(lti->resource);
	}
	if (server->active_text_input_v1 == lti) {
		server->active_text_input_v1 = NULL;
		if (emit_disable && !server->active_text_input) {
			emit_ime_disabled(server, wid);
		}
	}
}

static void ti_v1_activate_now(struct lwc_server *server,
		struct lwc_text_input_v1 *lti, struct wlr_surface *surf, bool force_show) {
	if (!lti || !lti->resource || !surf || !surf->resource) {
		return;
	}

	if (server->active_text_input_v1 && server->active_text_input_v1 != lti) {
		ti_v1_deactivate_internal(server, server->active_text_input_v1, false);
	}
	if (server->active_text_input) {
		server->active_text_input->has_emitted_serial = false;
		server->active_text_input = NULL;
	}

	bool surface_changed = (!lti->active || lti->surface != surf);
	if (lti->active && lti->surface != surf) {
		zwp_text_input_v1_send_leave(lti->resource);
	}

	ti_v1_set_surface(lti, surf);
	lti->active = true;
	lti->pending_activate = false;
	lti->panel_hidden = false;
	server->active_text_input_v1 = lti;

	if (surface_changed) {
		zwp_text_input_v1_send_enter(lti->resource, surf->resource);
		send_ti_v1_modifiers_map(lti->resource);
	}
	zwp_text_input_v1_send_input_panel_state(lti->resource, 1);
	emit_ime_state_for_ti_v1(server, lti, force_show);
}

static void handle_ti_v1_activate(struct wl_client *client, struct wl_resource *resource,
		struct wl_resource *seat_res, struct wl_resource *surface_res) {
	struct lwc_text_input_v1 *lti = wl_resource_get_user_data(resource);
	(void)client;
	(void)seat_res;
	if (!lti || !surface_res) {
		return;
	}
	struct wlr_surface *surf = wlr_surface_from_resource(surface_res);
	if (!surf) {
		return;
	}

	if (ti_v1_surface_matches_focused(lti->server, surf)) {
		ti_v1_activate_now(lti->server, lti, surf, true);
	} else {
		/* Startup race: client activated slightly before Android focused its window. */
		ti_v1_set_surface(lti, surf);
		lti->pending_activate = true;
		lti->panel_hidden = false;
	}
}

static void handle_ti_v1_deactivate(struct wl_client *client, struct wl_resource *resource,
		struct wl_resource *seat_res) {
	struct lwc_text_input_v1 *lti = wl_resource_get_user_data(resource);
	(void)client;
	(void)seat_res;
	if (!lti) {
		return;
	}
	ti_v1_deactivate_internal(lti->server, lti, true);
}

static void handle_ti_v1_show_input_panel(struct wl_client *client,
		struct wl_resource *resource) {
	struct lwc_text_input_v1 *lti = wl_resource_get_user_data(resource);
	(void)client;
	if (!lti) {
		return;
	}
	lti->panel_hidden = false;
	if (lti->active && lti->server->active_text_input_v1 == lti) {
		zwp_text_input_v1_send_input_panel_state(lti->resource, 1);
		emit_ime_state_for_ti_v1(lti->server, lti, true);
	} else if (lti->pending_activate && lti->surface &&
			ti_v1_surface_matches_focused(lti->server, lti->surface)) {
		ti_v1_activate_now(lti->server, lti, lti->surface, true);
	}
}

static void handle_ti_v1_hide_input_panel(struct wl_client *client,
		struct wl_resource *resource) {
	struct lwc_text_input_v1 *lti = wl_resource_get_user_data(resource);
	(void)client;
	if (!lti) {
		return;
	}
	lti->panel_hidden = true;
	if (lti->resource) {
		zwp_text_input_v1_send_input_panel_state(lti->resource, 0);
	}
	if (lti->server->active_text_input_v1 == lti && !lti->server->active_text_input) {
		uint32_t wid = win_id_for_surface(lti->server, lti->surface);
		emit_ime_disabled(lti->server, wid);
	}
}

static void handle_ti_v1_reset(struct wl_client *client, struct wl_resource *resource) {
	(void)client;
	(void)resource;
}

static void handle_ti_v1_set_surrounding_text(struct wl_client *client,
		struct wl_resource *resource, const char *text, uint32_t cursor, uint32_t anchor) {
	struct lwc_text_input_v1 *lti = wl_resource_get_user_data(resource);
	(void)client;
	if (!lti) {
		return;
	}
	free(lti->surrounding_text);
	lti->surrounding_text = text ? strdup(text) : NULL;
	lti->surrounding_cursor = cursor;
	lti->surrounding_anchor = anchor;
	lti->has_surrounding = (text != NULL);
}

static void handle_ti_v1_set_content_type(struct wl_client *client,
		struct wl_resource *resource, uint32_t hint, uint32_t purpose) {
	struct lwc_text_input_v1 *lti = wl_resource_get_user_data(resource);
	(void)client;
	if (!lti) {
		return;
	}
	lti->content_hint = hint;
	lti->content_purpose = ti_v1_map_purpose(purpose);
}

static void handle_ti_v1_set_cursor_rectangle(struct wl_client *client,
		struct wl_resource *resource, int32_t x, int32_t y, int32_t width, int32_t height) {
	struct lwc_text_input_v1 *lti = wl_resource_get_user_data(resource);
	(void)client;
	if (!lti) {
		return;
	}
	lti->cursor_x = x;
	lti->cursor_y = y;
	lti->cursor_w = width;
	lti->cursor_h = height;
}

static void handle_ti_v1_set_preferred_language(struct wl_client *client,
		struct wl_resource *resource, const char *language) {
	(void)client;
	(void)resource;
	(void)language;
}

static void handle_ti_v1_commit_state(struct wl_client *client,
		struct wl_resource *resource, uint32_t serial) {
	struct lwc_text_input_v1 *lti = wl_resource_get_user_data(resource);
	(void)client;
	if (!lti) {
		return;
	}
	lti->serial = serial;
	if (lti->active && !lti->panel_hidden && lti->server->active_text_input_v1 == lti) {
		emit_ime_state_for_ti_v1(lti->server, lti, false);
	}
}

static void handle_ti_v1_invoke_action(struct wl_client *client,
		struct wl_resource *resource, uint32_t button, uint32_t index) {
	(void)client;
	(void)resource;
	(void)button;
	(void)index;
}

static const struct zwp_text_input_v1_interface ti_v1_impl = {
	.activate = handle_ti_v1_activate,
	.deactivate = handle_ti_v1_deactivate,
	.show_input_panel = handle_ti_v1_show_input_panel,
	.hide_input_panel = handle_ti_v1_hide_input_panel,
	.reset = handle_ti_v1_reset,
	.set_surrounding_text = handle_ti_v1_set_surrounding_text,
	.set_content_type = handle_ti_v1_set_content_type,
	.set_cursor_rectangle = handle_ti_v1_set_cursor_rectangle,
	.set_preferred_language = handle_ti_v1_set_preferred_language,
	.commit_state = handle_ti_v1_commit_state,
	.invoke_action = handle_ti_v1_invoke_action,
};

static void handle_ti_v1_resource_destroy(struct wl_resource *resource) {
	struct lwc_text_input_v1 *lti = wl_resource_get_user_data(resource);
	if (!lti) {
		return;
	}
	struct lwc_server *server = lti->server;
	uint32_t wid = win_id_for_surface(server, lti->surface);

	lti->resource = NULL;
	lti->active = false;
	lti->pending_activate = false;
	ti_v1_set_surface(lti, NULL);

	if (server->active_text_input_v1 == lti) {
		server->active_text_input_v1 = NULL;
		if (!server->active_text_input) {
			emit_ime_disabled(server, wid);
		}
	}
	wl_list_remove(&lti->link);
	free(lti->surrounding_text);
	free(lti);
}

static void handle_ti_v1_mgr_create_text_input(struct wl_client *client,
		struct wl_resource *resource, uint32_t id) {
	struct lwc_server *server = wl_resource_get_user_data(resource);
	struct lwc_text_input_v1 *lti = calloc(1, sizeof(*lti));
	if (!lti) {
		wl_client_post_no_memory(client);
		return;
	}

	struct wl_resource *ti_res = wl_resource_create(
		client, &zwp_text_input_v1_interface, wl_resource_get_version(resource), id);
	if (!ti_res) {
		free(lti);
		wl_client_post_no_memory(client);
		return;
	}

	lti->server = server;
	lti->resource = ti_res;
	wl_list_insert(&server->text_inputs_v1, &lti->link);
	wl_resource_set_implementation(ti_res, &ti_v1_impl, lti, handle_ti_v1_resource_destroy);
}

static const struct zwp_text_input_manager_v1_interface ti_v1_mgr_impl = {
	.create_text_input = handle_ti_v1_mgr_create_text_input,
};

static void bind_text_input_manager_v1(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct lwc_server *server = data;
	struct wl_resource *res = wl_resource_create(
		client, &zwp_text_input_manager_v1_interface, version, id);
	if (!res) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(res, &ti_v1_mgr_impl, server, NULL);
}

static void commit_ti_v1_segment(struct lwc_text_input_v1 *lti, const char *seg, size_t len) {
	char stack_buf[512];
	char *buf = stack_buf;
	if (len >= sizeof(stack_buf)) {
		buf = malloc(len + 1);
		if (!buf) {
			return;
		}
	}
	memcpy(buf, seg, len);
	buf[len] = '\0';
	zwp_text_input_v1_send_commit_string(lti->resource, lti->serial, buf);
	if (buf != stack_buf) {
		free(buf);
	}
}

static bool ti_v1_can_delete_surrounding(const struct lwc_text_input_v1 *lti,
		uint32_t before_bytes, uint32_t after_bytes) {
	if (!lti || !lti->active || !lti->resource || !lti->has_surrounding) {
		return false;
	}
	if (lti->content_purpose == LINUX_WM_IME_PURPOSE_TERMINAL) {
		return false;
	}
	const char *surr = lti->surrounding_text;
	if (!surr || !surr[0]) {
		return false;
	}
	if (lti->surrounding_cursor != lti->surrounding_anchor) {
		return false;
	}
	size_t len = strlen(surr);
	uint32_t cur = lti->surrounding_cursor;
	if (cur > len || before_bytes > cur || after_bytes > len - cur) {
		return false;
	}
	return true;
}

/* ============================================================================
 * Focus Synchronization & IPC Dispatch
 * ============================================================================ */

void lwc_ime_on_focus_change(struct lwc_server *server,
		struct wlr_surface *old_surface, struct wlr_surface *new_surface) {
	if (!server) {
		return;
	}
	struct wl_client *new_client = (new_surface && new_surface->resource)
		? wl_resource_get_client(new_surface->resource) : NULL;

	if (server->active_text_input) {
		uint32_t old_wid = server->ime_win_id_reported;
		server->active_text_input->has_emitted_serial = false;
		server->active_text_input = NULL;
		emit_ime_disabled(server, old_wid);
	}

	if (server->active_text_input_v1) {
		ti_v1_deactivate_internal(server, server->active_text_input_v1, true);
	}

	struct lwc_text_input *lti;
	wl_list_for_each(lti, &server->text_inputs, link) {
		struct wlr_text_input_v3 *ti = lti->ti;
		if (!ti || !ti->resource) {
			continue;
		}
		if (old_surface && ti->focused_surface == old_surface) {
			lti->has_emitted_serial = false;
			wlr_text_input_v3_send_leave(ti);
		}
		if (new_surface && new_client &&
				wl_resource_get_client(ti->resource) == new_client) {
			lti->has_emitted_serial = false;
			wlr_text_input_v3_send_enter(ti, new_surface);
		}
	}

	if (new_surface) {
		struct lwc_text_input_v1 *lti1;
		wl_list_for_each(lti1, &server->text_inputs_v1, link) {
			if (lti1->pending_activate && lti1->surface &&
					ti_v1_surface_matches_focused(server, lti1->surface)) {
				ti_v1_activate_now(server, lti1, lti1->surface, true);
				break;
			}
		}
	}
}

void lwc_ime_replay_state(struct lwc_server *server) {
	if (!server || !server->ipc_client) {
		return;
	}
	if (server->active_text_input && server->active_text_input->ti &&
			server->active_text_input->ti->current_enabled) {
		/* Mark active state without forcing popup on passive IPC reconnect */
		server->ime_enabled_reported = true;
		server->ime_win_id_reported = win_id_for_ti(server, server->active_text_input->ti);
		emit_ime_state_for_ti(server, server->active_text_input, false);
	} else if (server->active_text_input_v1 && server->active_text_input_v1->active &&
			!server->active_text_input_v1->panel_hidden) {
		server->ime_enabled_reported = true;
		server->ime_win_id_reported = win_id_for_surface(
			server, server->active_text_input_v1->surface);
		emit_ime_state_for_ti_v1(server, server->active_text_input_v1, false);
	}
}

static void ensure_window_focused(struct lwc_server *server, uint32_t win_id) {
	if (win_id > 0) {
		struct lwc_window *win = lwc_window_find_by_id(server, win_id);
		if (win && win->mapped && server->focused_window != win) {
			lwc_window_set_focus(server, win, true);
		}
	}
}

static struct wlr_text_input_v3 *active_ti_v3_for_window(struct lwc_server *server,
		uint32_t win_id) {
	ensure_window_focused(server, win_id);
	if (server->active_text_input && server->active_text_input->ti &&
			server->active_text_input->ti->current_enabled) {
		return server->active_text_input->ti;
	}
	return NULL;
}

static struct lwc_text_input_v1 *active_ti_v1_for_window(struct lwc_server *server,
		uint32_t win_id) {
	ensure_window_focused(server, win_id);
	if (server->active_text_input_v1 && server->active_text_input_v1->active &&
			server->active_text_input_v1->resource) {
		return server->active_text_input_v1;
	}
	return NULL;
}

void lwc_ime_handle_commit(struct lwc_server *server, uint32_t win_id, const char *text) {
	if (!server || !text) {
		return;
	}
	struct wlr_text_input_v3 *ti = active_ti_v3_for_window(server, win_id);
	if (ti) {
		if (!strpbrk(text, "\r\n")) {
			wlr_text_input_v3_send_preedit_string(ti, NULL, 0, 0);
			wlr_text_input_v3_send_commit_string(ti, text);
			wlr_text_input_v3_send_done(ti);
			return;
		}
		/* Split newlines into real KEY_ENTER events so single-line fields
		 * (e.g. Firefox URL bar) trigger submission instead of ignoring "\n". */
		const char *p = text;
		bool cleared_preedit = false;
		while (*p) {
			const char *nl = strpbrk(p, "\r\n");
			if (!nl) {
				size_t rem = strlen(p);
				if (rem > 0) {
					commit_ti_v3_segment(ti, p, rem);
					cleared_preedit = true;
				}
				break;
			}
			if (nl > p) {
				commit_ti_v3_segment(ti, p, (size_t)(nl - p));
				cleared_preedit = true;
			} else if (!cleared_preedit) {
				wlr_text_input_v3_send_preedit_string(ti, NULL, 0, 0);
				wlr_text_input_v3_send_done(ti);
				cleared_preedit = true;
			}
			send_enter_key(server, win_id);
			if (nl[0] == '\r' && nl[1] == '\n') {
				p = nl + 2;
			} else {
				p = nl + 1;
			}
		}
		return;
	}

	struct lwc_text_input_v1 *ti1 = active_ti_v1_for_window(server, win_id);
	if (ti1) {
		if (!strpbrk(text, "\r\n")) {
			zwp_text_input_v1_send_commit_string(ti1->resource, ti1->serial, text);
			return;
		}
		const char *p = text;
		bool cleared_preedit = false;
		while (*p) {
			const char *nl = strpbrk(p, "\r\n");
			if (!nl) {
				size_t rem = strlen(p);
				if (rem > 0) {
					commit_ti_v1_segment(ti1, p, rem);
					cleared_preedit = true;
				}
				break;
			}
			if (nl > p) {
				commit_ti_v1_segment(ti1, p, (size_t)(nl - p));
				cleared_preedit = true;
			} else if (!cleared_preedit) {
				zwp_text_input_v1_send_preedit_cursor(ti1->resource, 0);
				zwp_text_input_v1_send_preedit_string(ti1->resource, ti1->serial, "", "");
				cleared_preedit = true;
			}
			send_enter_key(server, win_id);
			if (nl[0] == '\r' && nl[1] == '\n') {
				p = nl + 2;
			} else {
				p = nl + 1;
			}
		}
		return;
	}

	/* Fallback for XWayland and Wayland apps not implementing text-input-v3/v1 */
	lwc_input_inject_text_fallback(server, text);
}

void lwc_ime_handle_preedit(struct lwc_server *server, uint32_t win_id, const char *text,
		int32_t cursor_begin, int32_t cursor_end) {
	if (!server) {
		return;
	}
	struct wlr_text_input_v3 *ti = active_ti_v3_for_window(server, win_id);
	if (ti) {
		wlr_text_input_v3_send_preedit_string(ti,
			(text && text[0]) ? text : NULL, cursor_begin, cursor_end);
		wlr_text_input_v3_send_done(ti);
		return;
	}
	struct lwc_text_input_v1 *ti1 = active_ti_v1_for_window(server, win_id);
	if (ti1) {
		const char *s = (text && text[0]) ? text : "";
		size_t slen = strlen(s);
		int32_t cur = cursor_end >= 0 ? cursor_end : (int32_t)slen;
		if ((size_t)cur > slen) {
			cur = (int32_t)slen;
		}
		if (slen > 0) {
			zwp_text_input_v1_send_preedit_styling(ti1->resource, 0,
				(uint32_t)slen, ZWP_TEXT_INPUT_V1_PREEDIT_STYLE_UNDERLINE);
		}
		zwp_text_input_v1_send_preedit_cursor(ti1->resource, cur);
		zwp_text_input_v1_send_preedit_string(ti1->resource, ti1->serial, s, "");
	}
}

void lwc_ime_handle_delete_surrounding(struct lwc_server *server, uint32_t win_id,
		uint32_t before_bytes, uint32_t after_bytes,
		uint32_t before_chars, uint32_t after_chars) {
	if (!server) {
		return;
	}
	struct wlr_text_input_v3 *ti = active_ti_v3_for_window(server, win_id);
	if (ti_v3_can_delete_surrounding(ti, before_bytes, after_bytes)) {
		wlr_text_input_v3_send_delete_surrounding_text(ti, before_bytes, after_bytes);
		wlr_text_input_v3_send_done(ti);
		return;
	}
	struct lwc_text_input_v1 *ti1 = active_ti_v1_for_window(server, win_id);
	if (ti_v1_can_delete_surrounding(ti1, before_bytes, after_bytes)) {
		zwp_text_input_v1_send_delete_surrounding_text(ti1->resource,
			-(int32_t)before_bytes, before_bytes + after_bytes);
		zwp_text_input_v1_send_commit_string(ti1->resource, ti1->serial, "");
		return;
	}
	lwc_input_inject_backspace_delete(server, before_chars, after_chars);
}

void lwc_ime_init(struct lwc_server *server) {
	server->text_input_mgr = wlr_text_input_manager_v3_create(server->wl_display);
	server->new_text_input.notify = handle_new_text_input;
	wl_signal_add(&server->text_input_mgr->events.new_text_input, &server->new_text_input);

	server->text_input_v1_global = wl_global_create(
		server->wl_display, &zwp_text_input_manager_v1_interface, 1,
		server, bind_text_input_manager_v1);
	if (!server->text_input_v1_global) {
		wlr_log(WLR_ERROR, "Failed to create zwp_text_input_manager_v1 global");
	}
}

void lwc_ime_finish(struct lwc_server *server) {
	if (server->text_input_v1_global) {
		wl_global_destroy(server->text_input_v1_global);
		server->text_input_v1_global = NULL;
	}
	struct lwc_text_input_v1 *lti1, *tmp1;
	wl_list_for_each_safe(lti1, tmp1, &server->text_inputs_v1, link) {
		if (lti1->surface_listening) {
			wl_list_remove(&lti1->surface_destroy.link);
			lti1->surface_listening = false;
		}
		wl_list_remove(&lti1->link);
		free(lti1->surrounding_text);
		free(lti1);
	}
	server->active_text_input_v1 = NULL;
	if (server->text_input_mgr) {
		wl_list_remove(&server->new_text_input.link);
	}
}
