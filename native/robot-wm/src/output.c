#include "robot_wm.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int read_sysfs_int(const char *dir, const char *file, int fallback) {
	if (!dir || !dir[0]) {
		return fallback;
	}
	char path[256];
	snprintf(path, sizeof(path), "%s/%s", dir, file);
	FILE *f = fopen(path, "r");
	if (!f) {
		return fallback;
	}
	int val = fallback;
	if (fscanf(f, "%d", &val) != 1) {
		val = fallback;
	}
	fclose(f);
	return val;
}

static bool write_sysfs_int(const char *dir, const char *file, int val) {
	if (!dir || !dir[0]) {
		return false;
	}
	char path[256];
	snprintf(path, sizeof(path), "%s/%s", dir, file);
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0) {
		return false;
	}
	char buf[32];
	int n = snprintf(buf, sizeof(buf), "%d\n", val);
	bool ok = (n > 0 && write(fd, buf, (size_t)n) == n);
	close(fd);
	return ok;
}

static void backlight_save_and_blank(struct robot_output *out) {
	if (!out || !out->backlight_dir[0]) {
		return;
	}
	if (out->power_mode == ROBOT_DPMS_ON) {
		int cur = read_sysfs_int(out->backlight_dir, "brightness", -1);
		if (cur > 0) {
			out->saved_brightness = cur;
		}
	}
	write_sysfs_int(out->backlight_dir, "brightness", 0);
}

static void backlight_set_doze(struct robot_output *out) {
	if (!out || !out->backlight_dir[0]) {
		return;
	}
	if (out->power_mode == ROBOT_DPMS_ON) {
		int cur = read_sysfs_int(out->backlight_dir, "brightness", -1);
		if (cur > 0) {
			out->saved_brightness = cur;
		}
	}
	int bl_power = read_sysfs_int(out->backlight_dir, "bl_power", 0);
	if (bl_power != 0) {
		write_sysfs_int(out->backlight_dir, "bl_power", 0);
	}
	int max_b = read_sysfs_int(out->backlight_dir, "max_brightness", 15600);
	if (max_b <= 0) max_b = 15600;
	int doze_b = out->doze_brightness;
	if (doze_b <= 0 || doze_b > max_b) {
		doze_b = (max_b * 7) / 100;
		if (doze_b < 1) doze_b = 1;
	}
	write_sysfs_int(out->backlight_dir, "brightness", doze_b);
}

static void backlight_restore(struct robot_output *out) {
	if (!out || !out->backlight_dir[0]) {
		return;
	}
	int bl_power = read_sysfs_int(out->backlight_dir, "bl_power", 0);
	if (bl_power != 0) {
		write_sysfs_int(out->backlight_dir, "bl_power", 0);
	}
	int target = out->saved_brightness;
	if (target <= 0) {
		int cur = read_sysfs_int(out->backlight_dir, "brightness", 0);
		if (cur > 0) {
			target = cur;
		} else {
			int max_b = read_sysfs_int(out->backlight_dir, "max_brightness", 15600);
			if (max_b <= 0) max_b = 15600;
			target = (max_b * 35) / 100;
			if (target < 1) target = 1;
		}
	}
	out->saved_brightness = target;
	write_sysfs_int(out->backlight_dir, "brightness", target);
}

static void backlight_carryover_and_blank(struct robot_output *prev,
		struct robot_output *target, bool save_brightness) {
	if (!prev || !prev->backlight_dir[0]) {
		return;
	}
	if (save_brightness) {
		int cur = read_sysfs_int(prev->backlight_dir, "brightness", -1);
		if (cur > 0) {
			prev->saved_brightness = cur;
			if (target && target != prev && target->backlight_dir[0]) {
				int prev_max = read_sysfs_int(prev->backlight_dir, "max_brightness", 15600);
				int tgt_max = read_sysfs_int(target->backlight_dir, "max_brightness", 15600);
				if (prev_max > 0 && tgt_max > 0) {
					int mapped = (int)llround(((double)cur * (double)tgt_max) / (double)prev_max);
					if (mapped < 1) mapped = 1;
					if (mapped > tgt_max) mapped = tgt_max;
					target->saved_brightness = mapped;
				}
			}
		}
	}
	write_sysfs_int(prev->backlight_dir, "brightness", 0);
}

static bool transform_swaps_axes(enum wl_output_transform t) {
	return t == WL_OUTPUT_TRANSFORM_90 || t == WL_OUTPUT_TRANSFORM_270 ||
		t == WL_OUTPUT_TRANSFORM_FLIPPED_90 || t == WL_OUTPUT_TRANSFORM_FLIPPED_270;
}

static struct wlr_output_mode *pick_best_mode(struct wlr_output *wlr_output) {
	if (wl_list_empty(&wlr_output->modes)) {
		return NULL;
	}
	struct wlr_output_mode *pref = wlr_output_preferred_mode(wlr_output);
	struct wlr_output_mode *best = pref;
	struct wlr_output_mode *mode;

	/* Lock native/preferred panel resolution at highest refresh rate (120Hz) */
	wl_list_for_each(mode, &wlr_output->modes, link) {
		if (!best) {
			best = mode;
			continue;
		}
		if (pref && mode->width == pref->width && mode->height == pref->height) {
			if (mode->refresh > best->refresh) {
				best = mode;
			}
		} else if (!pref) {
			int64_t area = (int64_t)mode->width * mode->height;
			int64_t best_area = (int64_t)best->width * best->height;
			if (area > best_area || (area == best_area && mode->refresh > best->refresh)) {
				best = mode;
			}
		}
	}
	return best;
}

static void configure_blanc_profile(struct robot_output *out) {
	const char *name = out->wlr_output->name;

	/*
	 * CRITICAL FOR WAYDROID hwcomposer-wayland:
	 * Output scale MUST be 1.0 (1:1 physical pixels) so Android SurfaceFlinger
	 * renders natively at full 1080x2520 / 2232x2484 @ 120Hz with exact
	 * ro.sf.lcd_density and 0.0000px Goodix touch precision.
	 */
	if (name && strcmp(name, "DSI-1") == 0) {
		out->role = ROBOT_OUTPUT_OUTER;
		out->display_id = 1;
		out->layout_x = ROBOT_WM_OUTER_LAYOUT_X;
		out->layout_y = 0;
		out->power_mode = ROBOT_DPMS_OFF;
		out->android_want_power = ROBOT_DPMS_OFF;
		out->configured_transform = WL_OUTPUT_TRANSFORM_NORMAL;
		out->configured_scale = 1.0f;
		out->cutout = (struct robot_cutout){.x = 502, .y = 0, .w = 76, .h = 116};
		snprintf(out->backlight_dir, sizeof(out->backlight_dir),
			"/sys/class/backlight/9ac0000.dsi.0");
	} else if (name && strcmp(name, "DSI-2") == 0) {
		out->role = ROBOT_OUTPUT_INNER;
		out->display_id = 0;
		out->layout_x = 0;
		out->layout_y = 0;
		out->power_mode = ROBOT_DPMS_OFF;
		out->android_want_power = ROBOT_DPMS_OFF;
		enum wl_output_transform t = WL_OUTPUT_TRANSFORM_90;
		if (wlr_output_is_drm(out->wlr_output)) {
			enum wl_output_transform po =
				wlr_drm_connector_get_panel_orientation(out->wlr_output);
			if (po != WL_OUTPUT_TRANSFORM_NORMAL) {
				t = po;
			}
		}
		out->configured_transform = t;
		out->configured_scale = 1.0f;
		out->cutout = (struct robot_cutout){.x = 2080, .y = 0, .w = 152, .h = 116};
		snprintf(out->backlight_dir, sizeof(out->backlight_dir),
			"/sys/class/backlight/9ac3000.dsi.0");
	} else {
		out->role = ROBOT_OUTPUT_GENERIC;
		out->display_id = 0;
		out->layout_x = 0;
		out->layout_y = 0;
		out->power_mode = ROBOT_DPMS_ON;
		out->android_want_power = ROBOT_DPMS_ON;
		out->configured_transform = WL_OUTPUT_TRANSFORM_NORMAL;
		out->configured_scale = 1.0f;
		const char *env_scale = getenv("ROBOT_WM_SCALE");
		if (env_scale && env_scale[0]) {
			float s = strtof(env_scale, NULL);
			if (s >= 0.5f && s <= 6.0f) {
				out->configured_scale = s;
			}
		}
		out->cutout = (struct robot_cutout){0, 0, 0, 0};
	}
}

void robot_output_get_target_size(struct robot_output *out, int *w, int *h, int *refresh_mhz) {
	int tw = 0, th = 0, ref = 0;
	if (out && out->wlr_output) {
		struct wlr_output *wlr_out = out->wlr_output;
		if (wlr_out->enabled && wlr_out->width > 0 && wlr_out->height > 0) {
			wlr_output_transformed_resolution(wlr_out, &tw, &th);
			ref = wlr_out->refresh;
		} else {
			struct wlr_output_mode *mode = pick_best_mode(wlr_out);
			if (mode) {
				tw = mode->width;
				th = mode->height;
				ref = mode->refresh;
			} else if (wlr_output_is_headless(wlr_out) &&
					out->server->headless_width > 0 && out->server->headless_height > 0) {
				tw = out->server->headless_width;
				th = out->server->headless_height;
				ref = 120000;
			} else if (wlr_out->width > 0 && wlr_out->height > 0) {
				tw = wlr_out->width;
				th = wlr_out->height;
				ref = wlr_out->refresh;
			}
			if (transform_swaps_axes(out->configured_transform)) {
				int tmp = tw;
				tw = th;
				th = tmp;
			}
		}
	}
	if (w) *w = tw;
	if (h) *h = th;
	if (refresh_mhz) *refresh_mhz = ref;
}

void robot_output_get_oriented_size(struct robot_output *out, int *w, int *h) {
	robot_output_get_target_size(out, w, h, NULL);
}

void robot_output_get_logical_size(struct robot_output *out, int *w, int *h) {
	if (!out || !out->wlr_output) {
		if (w) *w = 0;
		if (h) *h = 0;
		return;
	}
	if (out->wlr_output->enabled && out->wlr_output->width > 0 && out->wlr_output->height > 0) {
		int ew = 0, eh = 0;
		wlr_output_effective_resolution(out->wlr_output, &ew, &eh);
		if (w) *w = ew;
		if (h) *h = eh;
		return;
	}
	int tw = 0, th = 0;
	robot_output_get_target_size(out, &tw, &th, NULL);
	float s = out->configured_scale > 0.0f ? out->configured_scale : 1.0f;
	if (w) *w = (int)lroundf((float)tw / s);
	if (h) *h = (int)lroundf((float)th / s);
}

struct robot_output *robot_output_find_by_name(struct robot_server *server, const char *name) {
	if (!name || !name[0]) {
		return NULL;
	}
	struct robot_output *out;
	wl_list_for_each(out, &server->outputs, link) {
		if (out->wlr_output->name && strcmp(out->wlr_output->name, name) == 0) {
			return out;
		}
	}
	return NULL;
}

struct robot_output *robot_output_find_by_role(struct robot_server *server,
		enum robot_output_role role) {
	struct robot_output *out;
	wl_list_for_each(out, &server->outputs, link) {
		if (out->role == role) {
			return out;
		}
	}
	return NULL;
}

struct robot_output *robot_output_find_by_display_id(struct robot_server *server, int display_id) {
	if (display_id < 0) {
		return NULL;
	}
	struct robot_output *out;
	wl_list_for_each(out, &server->outputs, link) {
		if (out->display_id == display_id) {
			return out;
		}
	}
	return NULL;
}

struct robot_output *robot_output_resolve_selector(struct robot_server *server,
		const char *sel, int numeric_id) {
	if (numeric_id == 0) {
		struct robot_output *out = robot_output_find_by_display_id(server, 0);
		return out ? out : robot_output_find_by_role(server, ROBOT_OUTPUT_INNER);
	}
	if (numeric_id == 1) {
		struct robot_output *out = robot_output_find_by_display_id(server, 1);
		return out ? out : robot_output_find_by_role(server, ROBOT_OUTPUT_OUTER);
	}
	if (!sel || !sel[0]) {
		return NULL;
	}
	if (strcmp(sel, "0") == 0 || strcasecmp(sel, "inner") == 0 || strcmp(sel, "DSI-2") == 0) {
		struct robot_output *out = robot_output_find_by_display_id(server, 0);
		return out ? out : robot_output_find_by_role(server, ROBOT_OUTPUT_INNER);
	}
	if (strcmp(sel, "1") == 0 || strcasecmp(sel, "outer") == 0 || strcmp(sel, "DSI-1") == 0) {
		struct robot_output *out = robot_output_find_by_display_id(server, 1);
		return out ? out : robot_output_find_by_role(server, ROBOT_OUTPUT_OUTER);
	}
	if (strcasecmp(sel, "active") == 0) {
		return server->active_output;
	}
	return robot_output_find_by_name(server, sel);
}

static void fill_output_state(struct robot_output *out, struct wlr_output_state *state,
		bool enable) {
	struct wlr_output *wlr_out = out->wlr_output;
	wlr_output_state_init(state);
	wlr_output_state_set_enabled(state, enable);

	if (enable) {
		struct wlr_output_mode *mode = pick_best_mode(wlr_out);
		if (mode) {
			wlr_output_state_set_mode(state, mode);
		} else if (wlr_output_is_headless(wlr_out) &&
				out->server->headless_width > 0 && out->server->headless_height > 0) {
			wlr_output_state_set_custom_mode(state,
				out->server->headless_width, out->server->headless_height, 120000);
		}
		wlr_output_state_set_transform(state, out->configured_transform);
		wlr_output_state_set_scale(state, out->configured_scale);
	}
}

static bool commit_output_enabled(struct robot_output *out, bool enable) {
	struct wlr_output *wlr_out = out->wlr_output;
	struct wlr_output_state state;
	fill_output_state(out, &state, enable);

	bool ok = wlr_output_commit_state(wlr_out, &state);
	wlr_output_state_finish(&state);
	if (!ok) {
		wlr_log(WLR_ERROR, "Failed to commit output %s (enable=%d)",
			wlr_out->name ? wlr_out->name : "?", enable);
	}
	return ok;
}

static bool commit_output_switch(struct robot_server *server, struct robot_output *target,
		bool display_lit) {
	/*
	 * Fast path: combine disabling outgoing output(s) and enabling target into a
	 * single DRM atomic ioctl via wlr_backend_commit() (guarded by wlr_backend_test).
	 * Falls back transparently to sequential disable-then-enable if the DRM driver
	 * requires CRTC/DPU resources to be freed in a separate commit.
	 */
	size_t change_count = 0;
	bool disabling_other = false;
	struct robot_output *out;
	wl_list_for_each(out, &server->outputs, link) {
		if (out == target) {
			change_count++;
		} else if (out->wlr_output->enabled) {
			disabling_other = true;
			change_count++;
		}
	}

	if (display_lit && disabling_other && target && change_count >= 2) {
		struct wlr_backend_output_state *states = calloc(change_count, sizeof(*states));
		if (states) {
			size_t idx = 0;
			wl_list_for_each(out, &server->outputs, link) {
				if (out != target && !out->wlr_output->enabled) {
					continue;
				}
				states[idx].output = out->wlr_output;
				fill_output_state(out, &states[idx].base, out == target);
				idx++;
			}
			bool atomic_ok = wlr_backend_test(server->backend, states, idx) &&
				wlr_backend_commit(server->backend, states, idx);
			for (size_t i = 0; i < idx; i++) {
				wlr_output_state_finish(&states[i].base);
			}
			free(states);
			if (atomic_ok) {
				wlr_log(WLR_DEBUG, "Switched to %s via single atomic DRM commit",
					target->wlr_output->name ? target->wlr_output->name : "?");
				return true;
			}
			wlr_log(WLR_DEBUG, "Single atomic switch rejected, using 2-step disable/enable");
		}
	}

	/* 2-step fallback: disable inactive outputs FIRST (drm_panel_follower suspends touch/OLED) */
	wl_list_for_each(out, &server->outputs, link) {
		if (out == target) {
			continue;
		}
		if (out->wlr_output->enabled) {
			wlr_log(WLR_INFO, "Disabling inactive output %s", out->wlr_output->name);
			commit_output_enabled(out, false);
		}
	}

	if (!target) {
		return false;
	}
	if (display_lit) {
		bool need_commit = !target->wlr_output->enabled ||
			target->wlr_output->transform != target->configured_transform ||
			fabsf(target->wlr_output->scale - target->configured_scale) > 0.001f;
		return need_commit ? commit_output_enabled(target, true) : true;
	}
	if (target->wlr_output->enabled) {
		return commit_output_enabled(target, false);
	}
	return true;
}

struct frame_match_ctx {
	int target_w;
	int target_h;
	bool matched;
};

static void check_scene_buffer_cb(struct wlr_scene_buffer *sbuf, int sx, int sy, void *data) {
	struct frame_match_ctx *ctx = data;
	(void)sx;
	(void)sy;
	if (ctx->matched || !sbuf || !sbuf->buffer) {
		return;
	}
	int bw = sbuf->buffer->width;
	int bh = sbuf->buffer->height;
	if (bw <= 1 || bh <= 1) {
		return;
	}
	if ((bw == ctx->target_w && bh == ctx->target_h) ||
			(bw == ctx->target_h && bh == ctx->target_w)) {
		ctx->matched = true;
	}
}

static bool scene_has_matching_frame(struct robot_server *server, int target_w, int target_h) {
	if (target_w <= 0 || target_h <= 0) {
		return true;
	}
	struct frame_match_ctx ctx = {
		.target_w = target_w,
		.target_h = target_h,
		.matched = false,
	};
	if (server->layer_apps) {
		wlr_scene_node_for_each_buffer(&server->layer_apps->node, check_scene_buffer_cb, &ctx);
	}
	if (!ctx.matched && server->layer_fullscreen) {
		wlr_scene_node_for_each_buffer(&server->layer_fullscreen->node, check_scene_buffer_cb, &ctx);
	}
	return ctx.matched;
}

static bool window_has_matching_frame(struct robot_window *win, int target_w, int target_h) {
	if (!win || !win->scene_tree || target_w <= 0 || target_h <= 0) {
		return true;
	}
	struct frame_match_ctx ctx = {
		.target_w = target_w,
		.target_h = target_h,
		.matched = false,
	};
	wlr_scene_node_for_each_buffer(&win->scene_tree->node, check_scene_buffer_cb, &ctx);
	return ctx.matched;
}

static bool has_any_mapped_window(struct robot_server *server) {
	struct robot_window *win;
	wl_list_for_each(win, &server->windows, link) {
		if (win->mapped) {
			return true;
		}
	}
	return false;
}

static uint64_t touch_settle_ms(struct robot_server *server, bool after_reveal) {
	const char *env = getenv("ROBOT_WM_TOUCH_SETTLE_MS");
	if (env && env[0]) {
		int v = atoi(env);
		if (v < 0) v = 0;
		if (v > 2000) v = 2000;
		return (uint64_t)v;
	}
	if (server && server->headless_mode) {
		return 0;
	}
	return after_reveal
		? ROBOT_WM_TOUCH_SETTLE_AFTER_REVEAL_MS
		: ROBOT_WM_TOUCH_SETTLE_AFTER_ENABLE_MS;
}

static void cancel_all_fold_reveals(struct robot_server *server) {
	struct robot_output *out;
	wl_list_for_each(out, &server->outputs, link) {
		out->pending_fold_reveal = false;
	}
	if (server->fold_reveal_timer) {
		wl_event_source_timer_update(server->fold_reveal_timer, 0);
	}
}

static void complete_fold_reveal(struct robot_output *out, const char *reason) {
	if (!out || !out->pending_fold_reveal) {
		return;
	}
	struct robot_server *server = out->server;
	uint64_t elapsed = robot_now_ms() - out->reveal_start_ms;
	out->pending_fold_reveal = false;
	if (server->fold_reveal_timer) {
		wl_event_source_timer_update(server->fold_reveal_timer, 0);
	}

	if (out->power_mode != ROBOT_DPMS_OFF && out == server->active_output &&
			out->wlr_output && out->wlr_output->enabled) {
		int cur = read_sysfs_int(out->backlight_dir, "brightness", 0);
		if (cur <= 0) {
			if (out->power_mode == ROBOT_DPMS_DOZE) {
				backlight_set_doze(out);
			} else {
				backlight_restore(out);
			}
		} else if (out->power_mode == ROBOT_DPMS_DOZE) {
			out->doze_brightness = cur;
		} else if (out->power_mode == ROBOT_DPMS_ON) {
			out->saved_brightness = cur;
		}
		/* Suppress LTPO OLED emission-turn-on / fold-grip capacitive transient */
		robot_input_suppress_output_touch(out, touch_settle_ms(server, true));
	}

	wlr_log(WLR_INFO, "Fold reveal %s (%dx%d) after %llums (reason=%s)",
		out->wlr_output && out->wlr_output->name ? out->wlr_output->name : "?",
		out->reveal_target_w, out->reveal_target_h,
		(unsigned long long)elapsed, reason ? reason : "unknown");
}

static int handle_fold_reveal_timeout(void *data) {
	struct robot_server *server = data;
	if (server->active_output && server->active_output->pending_fold_reveal) {
		complete_fold_reveal(server->active_output, "timeout");
	}
	return 0;
}

static int handle_power_wake_watchdog(void *data) {
	struct robot_server *server = data;
	if (server->dpms_mode != ROBOT_DPMS_ON) {
		wlr_log(WLR_INFO, "Power wake watchdog fired -> waking Hall-selected display locally");
		server->dpms_mode = ROBOT_DPMS_ON;
		robot_output_apply_active(server, true);
		robot_ipc_broadcast_dpms(server, ROBOT_DPMS_ON, "watchdog");
	}
	return 0;
}

void robot_output_arm_power_wake_watchdog(struct robot_server *server) {
	if (server && server->power_wake_watchdog) {
		wl_event_source_timer_update(server->power_wake_watchdog,
			ROBOT_WM_POWER_WAKE_WATCHDOG_MS);
	}
}

void robot_output_reveal_backlight_now(struct robot_server *server, const char *reason) {
	if (server && server->active_output && server->active_output->pending_fold_reveal) {
		complete_fold_reveal(server->active_output, reason ? reason : "ipc");
	}
}

static void attach_output_to_layout(struct robot_server *server, struct robot_output *out) {
	struct wlr_output_layout_output *lo =
		wlr_output_layout_add(server->output_layout, out->wlr_output, out->layout_x, out->layout_y);
	if (!out->scene_output) {
		out->scene_output = wlr_scene_output_create(server->scene, out->wlr_output);
		if (lo && out->scene_output) {
			wlr_scene_output_layout_add_output(server->scene_layout, lo, out->scene_output);
		}
	}
}

static void detach_output_from_layout(struct robot_server *server, struct robot_output *out) {
	wlr_output_layout_remove(server->output_layout, out->wlr_output);
	if (out->scene_output) {
		wlr_scene_output_destroy(out->scene_output);
		out->scene_output = NULL;
	}
}

void robot_output_apply_active(struct robot_server *server, bool emit_ipc) {
	if (wl_list_empty(&server->outputs)) {
		server->active_output = NULL;
		return;
	}

	struct robot_output *outer = robot_output_find_by_role(server, ROBOT_OUTPUT_OUTER);
	struct robot_output *inner = robot_output_find_by_role(server, ROBOT_OUTPUT_INNER);
	struct robot_output *target = NULL;

	if (outer && inner) {
		bool want_folded = server->fold.folded;
		if (server->fold.mode == ROBOT_FOLD_MODE_OUTER) {
			want_folded = true;
		} else if (server->fold.mode == ROBOT_FOLD_MODE_INNER) {
			want_folded = false;
		}
		server->fold.folded = want_folded;
		target = want_folded ? outer : inner;
	} else if (inner) {
		server->fold.folded = false;
		target = inner;
	} else if (outer) {
		server->fold.folded = true;
		target = outer;
	} else {
		target = wl_container_of(server->outputs.next, target, link);
	}

	uint64_t t0 = robot_now_ms();
	struct robot_output *prev_active = server->active_output;
	bool switching_output = (prev_active != NULL && prev_active != target);
	bool was_off = !target->wlr_output->enabled;
	bool display_lit = (server->dpms_mode != ROBOT_DPMS_OFF);
	bool mapped_windows = has_any_mapped_window(server);

	cancel_all_fold_reveals(server);

	if (switching_output || !display_lit || was_off) {
		robot_input_cancel_all_touches(server);
		robot_input_disable_all_touch_devices(server);
		wl_display_flush_clients(server->wl_display);
	}

	/*
	 * Carry over normalized brightness ratio from outgoing panel and blank it
	 * before DRM disable so brightness stays consistent and shutdown is glitch-free.
	 */
	if (switching_output && prev_active->wlr_output->enabled) {
		backlight_carryover_and_blank(prev_active, target,
			server->dpms_mode == ROBOT_DPMS_ON);
	} else if (!display_lit && target && target->wlr_output->enabled) {
		backlight_save_and_blank(target);
	}

	server->active_output = target;

	int target_w = 0, target_h = 0, target_refresh = 0;
	robot_output_get_target_size(target, &target_w, &target_h, &target_refresh);

	/*
	 * Step 1 (PIPELINED PRE-NOTIFY BEFORE BLOCKING DRM MODESET):
	 * Immediately push FOLD_STATE/fold_changed + xdg_toplevel.configure(new_w, new_h)
	 * and flush Wayland clients BEFORE calling drmModeAtomicCommit, so Android
	 * DeviceStateManager / SurfaceFlinger / WM / SystemUI relayout and render the
	 * first new-screen frame in parallel while the MIPI DSI panel powers on!
	 */
	if (switching_output) {
		if (emit_ipc) {
			robot_ipc_broadcast_fold(server);
		}
		if (target_w > 0 && target_h > 0) {
			int lw = target_w, lh = target_h;
			robot_output_get_logical_size(target, &lw, &lh);
			robot_xdg_preconfigure_for_size(server, lw, lh);
		}
		wl_display_flush_clients(server->wl_display);
	}
	uint64_t t_pre = robot_now_ms();

	/*
	 * Step 2 (DRM MODESET + CLEAN DARK PANEL BRING-UP):
	 * When switching live between panels with mapped windows, hold incoming backlight
	 * at 0 until the first frame matching the new dimensions commits (Android
	 * ScreenOnBlocker equivalent, guarded by a 250ms hard failsafe timeout).
	 */
	bool want_reveal_hold = (display_lit && switching_output && mapped_windows &&
		target->backlight_dir[0] != '\0' && target_w > 0 && target_h > 0);
	if (want_reveal_hold) {
		write_sysfs_int(target->backlight_dir, "brightness", 0);
	}

	bool committed = commit_output_switch(server, target, display_lit);
	if (want_reveal_hold && committed) {
		/* Keep dark if panel enable initialized a non-zero default backlight */
		write_sysfs_int(target->backlight_dir, "brightness", 0);
	}
	uint64_t t_drm = robot_now_ms();

	/* Update per-output power_mode tracking cleanly */
	struct robot_output *pout;
	wl_list_for_each(pout, &server->outputs, link) {
		if (pout == target) {
			pout->power_mode = (display_lit && pout->wlr_output->enabled)
				? server->dpms_mode : ROBOT_DPMS_OFF;
		} else {
			pout->power_mode = ROBOT_DPMS_OFF;
		}
		if (server->display_control == ROBOT_DISPLAY_CTRL_LOCAL) {
			pout->android_want_power = pout->power_mode;
		}
	}

	/*
	 * Step 3 (ATTACH NEW OUTPUT BEFORE DETACHING OLD):
	 * Prevents window->outputs_entered in Waydroid hwcomposer from dipping to 0
	 * mid-switch and churning update_screen_power().
	 */
	attach_output_to_layout(server, target);
	struct robot_output *out;
	wl_list_for_each(out, &server->outputs, link) {
		if (out != target) {
			detach_output_from_layout(server, out);
		}
	}

	/* Step 4: Cancel stale touches, arm post-switch settle window, remap Goodix touch & sync */
	if (switching_output || !display_lit || was_off) {
		robot_input_cancel_all_touches(server);
	}
	if (display_lit && committed && target->wlr_output->enabled &&
			(switching_output || was_off)) {
		robot_input_suppress_output_touch(target, touch_settle_ms(server, false));
	}
	robot_input_remap_touch_devices(server);
	robot_splash_arrange(server);
	robot_layer_arrange(server);
	robot_xdg_arrange_all(server);
	robot_wm_refocus_top(server);
	robot_output_manager_update(server);

	/* Step 5: Reveal backlight immediately or arm frame-synced reveal + 250ms failsafe */
	if (display_lit && committed && target->wlr_output->enabled) {
		int ow = 0, oh = 0, lw = 0, lh = 0;
		robot_output_get_oriented_size(target, &ow, &oh);
		robot_output_get_logical_size(target, &lw, &lh);

		if (want_reveal_hold) {
			struct robot_window *pwin = robot_window_find_pinned(server, target->display_id);
			target->pending_fold_reveal = true;
			target->reveal_target_w = ow;
			target->reveal_target_h = oh;
			target->reveal_wait_seq = pwin ? pwin->commit_seq : 0;
			target->reveal_start_ms = t_drm;
			if (server->fold_reveal_timer) {
				wl_event_source_timer_update(server->fold_reveal_timer,
					ROBOT_WM_FOLD_REVEAL_TIMEOUT_MS);
			}
		} else {
			if (server->dpms_mode == ROBOT_DPMS_DOZE) {
				backlight_set_doze(target);
			} else {
				backlight_restore(target);
			}
		}

		wlr_output_schedule_frame(target->wlr_output);

		wlr_log(WLR_INFO,
			"Active output %s: %dx%d px (logical %dx%d, scale=%.2f, transform=%s, refresh=%d mHz) "
			"[pre=%llums drm=%llums reveal_hold=%d]",
			target->wlr_output->name, ow, oh, lw, lh,
			target->wlr_output->scale,
			robot_transform_to_str(target->wlr_output->transform),
			target->wlr_output->refresh,
			(unsigned long long)(t_pre - t0),
			(unsigned long long)(t_drm - t_pre),
			want_reveal_hold ? 1 : 0);
	}

	if (!switching_output && emit_ipc) {
		robot_ipc_broadcast_fold(server);
	}
	if (emit_ipc) {
		robot_ipc_broadcast_display_power(server, target, target->power_mode, "fold");
	}
	wl_display_flush_clients(server->wl_display);
}

static bool output_matches_fold_state(const struct robot_server *server,
		const struct robot_output *out) {
	if (!server || !out) {
		return false;
	}
	if (server->fold.folded) {
		return out->role == ROBOT_OUTPUT_OUTER || out->display_id == 1;
	}
	return out->role == ROBOT_OUTPUT_INNER || out->display_id == 0;
}

static bool activate_physical_output(struct robot_server *server, struct robot_output *target,
		enum robot_dpms_mode mode, const char *rstr) {
	/*
	 * Enforce safe blanc DPU mutual exclusion: if the other DSI output is currently
	 * enabled, carry over its brightness ratio, blank it, and disable it atomically/first
	 * before enabling target! (Preserves prev_enabled->android_want_power intact.)
	 */
	uint64_t t0 = robot_now_ms();
	struct robot_output *prev_enabled = NULL;
	struct robot_output *it;
	wl_list_for_each(it, &server->outputs, link) {
		if (it != target && it->wlr_output && it->wlr_output->enabled) {
			prev_enabled = it;
			break;
		}
	}

	/*
	 * Zero-flicker in-place ON <-> DOZE fast path when target is already the sole
	 * enabled physical output: save/apply brightness cleanly without modeset, touch
	 * teardown, or Wayland layout churn so SystemUI AOD animations stay seamless.
	 */
	if (!prev_enabled && target == server->active_output && target->wlr_output->enabled &&
			target->power_mode != ROBOT_DPMS_OFF) {
		enum robot_dpms_mode prev_mode = target->power_mode;
		enum robot_dpms_mode prev_dpms = server->dpms_mode;
		if (prev_mode == ROBOT_DPMS_ON && mode == ROBOT_DPMS_DOZE) {
			int cur = read_sysfs_int(target->backlight_dir, "brightness", -1);
			if (cur > 0) {
				target->saved_brightness = cur;
			}
			robot_input_cancel_all_touches(server);
		}
		target->power_mode = mode;
		server->dpms_mode = mode;

		if (!target->pending_fold_reveal) {
			if (mode == ROBOT_DPMS_DOZE) {
				backlight_set_doze(target);
			} else {
				backlight_restore(target);
			}
		}
		if (mode == ROBOT_DPMS_ON) {
			robot_input_notify_activity(server);
			wlr_output_schedule_frame(target->wlr_output);
		}

		wlr_log(WLR_INFO,
			"Display power %d (%s/%s) in-place %s -> %s (reason=%s, saved_bl=%d, doze_bl=%d)",
			target->display_id, robot_output_alias(target),
			target->wlr_output->name ? target->wlr_output->name : "?",
			robot_dpms_mode_to_str(prev_mode), robot_dpms_mode_to_str(mode),
			rstr, target->saved_brightness, target->doze_brightness);

		robot_ipc_broadcast_display_power(server, target, mode, rstr);
		if (prev_dpms != mode) {
			robot_ipc_broadcast_dpms(server, mode, rstr);
		}
		wl_display_flush_clients(server->wl_display);
		return true;
	}

	cancel_all_fold_reveals(server);

	/* Cancel & flush active touches BEFORE blocking DRM modeset (~450ms) */
	robot_input_cancel_all_touches(server);
	robot_input_disable_all_touch_devices(server);
	wl_display_flush_clients(server->wl_display);

	if (prev_enabled) {
		backlight_carryover_and_blank(prev_enabled, target,
			prev_enabled->power_mode == ROBOT_DPMS_ON);
	}

	struct robot_window *pwin = robot_window_find_pinned(server, target->display_id);
	uint64_t wait_seq = pwin ? pwin->commit_seq : 0;
	bool was_off = !target->wlr_output->enabled;
	bool want_reveal_hold = (was_off && target->backlight_dir[0] != '\0' &&
		(pwin != NULL || has_any_mapped_window(server)));

	if (want_reveal_hold) {
		write_sysfs_int(target->backlight_dir, "brightness", 0);
	}

	if (!commit_output_switch(server, target, true)) {
		robot_input_remap_touch_devices(server);
		return false;
	}
	if (want_reveal_hold) {
		write_sysfs_int(target->backlight_dir, "brightness", 0);
	}
	uint64_t t_drm = robot_now_ms();

	if (prev_enabled) {
		prev_enabled->power_mode = ROBOT_DPMS_OFF;
		prev_enabled->touch_suppress_until_ms = 0;
	}
	if (target->power_mode == ROBOT_DPMS_ON && mode == ROBOT_DPMS_DOZE) {
		int cur = read_sysfs_int(target->backlight_dir, "brightness", -1);
		if (cur > 0) {
			target->saved_brightness = cur;
		}
	}
	target->power_mode = mode;
	server->active_output = target;
	enum robot_dpms_mode prev_dpms = server->dpms_mode;
	server->dpms_mode = mode;

	/* Attach target at its fixed disjoint origin BEFORE detaching disabled output(s) */
	attach_output_to_layout(server, target);
	wl_list_for_each(it, &server->outputs, link) {
		if (it != target && !it->wlr_output->enabled) {
			detach_output_from_layout(server, it);
		}
	}

	robot_input_cancel_all_touches(server);
	if (was_off || prev_enabled != NULL) {
		robot_input_suppress_output_touch(target, touch_settle_ms(server, false));
	}
	robot_input_remap_touch_devices(server);
	robot_splash_arrange(server);
	robot_layer_arrange(server);
	robot_xdg_arrange_all(server);
	robot_wm_refocus_top(server);
	robot_output_manager_update(server);

	int ow = 0, oh = 0;
	robot_output_get_oriented_size(target, &ow, &oh);
	if (want_reveal_hold) {
		target->pending_fold_reveal = true;
		target->reveal_target_w = ow;
		target->reveal_target_h = oh;
		target->reveal_wait_seq = wait_seq;
		target->reveal_start_ms = t_drm;
		if (server->fold_reveal_timer) {
			wl_event_source_timer_update(server->fold_reveal_timer,
				ROBOT_WM_FOLD_REVEAL_TIMEOUT_MS);
		}
	} else {
		if (mode == ROBOT_DPMS_DOZE) {
			backlight_set_doze(target);
		} else {
			backlight_restore(target);
		}
	}

	if (mode == ROBOT_DPMS_ON) {
		robot_input_notify_activity(server);
	}
	wlr_output_schedule_frame(target->wlr_output);

	wlr_log(WLR_INFO,
		"Display power %d (%s/%s) -> %s (%dx%d, reason=%s, drm=%llums, reveal_hold=%d)",
		target->display_id, robot_output_alias(target),
		target->wlr_output->name ? target->wlr_output->name : "?",
		robot_dpms_mode_to_str(mode), ow, oh, rstr,
		(unsigned long long)(t_drm - t0), want_reveal_hold ? 1 : 0);

	if (prev_enabled) {
		robot_ipc_broadcast_display_power(server, prev_enabled, ROBOT_DPMS_OFF, rstr);
	}
	robot_ipc_broadcast_display_power(server, target, mode, rstr);
	if (prev_dpms != mode) {
		robot_ipc_broadcast_dpms(server, mode, rstr);
	}
	wl_display_flush_clients(server->wl_display);
	return true;
}

bool robot_output_set_display_power(struct robot_server *server, struct robot_output *target,
		enum robot_dpms_mode mode, const char *reason) {
	if (!server || !target || !target->wlr_output) {
		return false;
	}
	const char *rstr = reason ? reason : "ipc";

	if (server->power_wake_watchdog) {
		wl_event_source_timer_update(server->power_wake_watchdog, 0);
	}
	if (server->fold.fallback_timer) {
		wl_event_source_timer_update(server->fold.fallback_timer, 0);
	}

	/* Record Android's desired power state separately from physical DRM mutual exclusion */
	target->android_want_power = mode;

	if (mode == ROBOT_DPMS_OFF) {
		/*
		 * Check if another output is still wanted ON/DOZE by Android (e.g. cold boot
		 * dual-ON or overlapping switch): promote it immediately so we NEVER leave
		 * both panels dark while Android expects one display lit!
		 */
		struct robot_output *promote = NULL;
		struct robot_output *it;
		wl_list_for_each(it, &server->outputs, link) {
			if (it != target && it->android_want_power != ROBOT_DPMS_OFF &&
					it->wlr_output && !it->wlr_output->enabled) {
				if (!promote || output_matches_fold_state(server, it)) {
					promote = it;
				}
			}
		}
		if (promote) {
			wlr_log(WLR_INFO,
				"Display %d -> off: promoting still-wanted display %d (%s/%s) -> %s",
				target->display_id, promote->display_id, robot_output_alias(promote),
				promote->wlr_output->name ? promote->wlr_output->name : "?",
				robot_dpms_mode_to_str(promote->android_want_power));
			return activate_physical_output(server, promote, promote->android_want_power, rstr);
		}

		/* Fast idempotent no-op if already physically OFF */
		if (target->power_mode == ROBOT_DPMS_OFF && !target->wlr_output->enabled) {
			return true;
		}

		if (target->pending_fold_reveal) {
			target->pending_fold_reveal = false;
			if (server->fold_reveal_timer) {
				wl_event_source_timer_update(server->fold_reveal_timer, 0);
			}
		}
		if (target->wlr_output->enabled) {
			if (target->power_mode == ROBOT_DPMS_ON) {
				int cur = read_sysfs_int(target->backlight_dir, "brightness", -1);
				if (cur > 0) {
					target->saved_brightness = cur;
				}
			}
			write_sysfs_int(target->backlight_dir, "brightness", 0);
			robot_input_cancel_all_touches(server);
			robot_input_disable_all_touch_devices(server);
			wl_display_flush_clients(server->wl_display);
			if (!commit_output_enabled(target, false)) {
				robot_input_remap_touch_devices(server);
				return false;
			}
		}
		target->power_mode = ROBOT_DPMS_OFF;
		target->touch_suppress_until_ms = 0;

		bool any_enabled = false;
		wl_list_for_each(it, &server->outputs, link) {
			if (it->wlr_output && it->wlr_output->enabled) {
				any_enabled = true;
				break;
			}
		}
		if (!any_enabled) {
			enum robot_dpms_mode prev_dpms = server->dpms_mode;
			server->dpms_mode = ROBOT_DPMS_OFF;
			if (prev_dpms != ROBOT_DPMS_OFF) {
				robot_ipc_broadcast_dpms(server, ROBOT_DPMS_OFF, rstr);
			}
		}

		robot_input_remap_touch_devices(server);
		robot_output_manager_update(server);
		wlr_log(WLR_INFO, "Display power %d (%s/%s) -> off (reason=%s)",
			target->display_id, robot_output_alias(target),
			target->wlr_output->name ? target->wlr_output->name : "?", rstr);
		robot_ipc_broadcast_display_power(server, target, ROBOT_DPMS_OFF, rstr);
		wl_display_flush_clients(server->wl_display);
		return true;
	}

	/*
	 * mode == ROBOT_DPMS_ON or ROBOT_DPMS_DOZE:
	 * If ANOTHER output is currently wanted ON/DOZE AND matches the live Hall fold
	 * state while `target` does NOT (e.g. SurfaceFlinger cold-boot powering BOTH
	 * internal displays ON simultaneously before DeviceStateManager disables the
	 * inactive panel), keep the fold-matching panel physically lit instead of
	 * evicting it!
	 */
	if (server->display_control == ROBOT_DISPLAY_CTRL_ANDROID &&
			!output_matches_fold_state(server, target)) {
		struct robot_output *it;
		wl_list_for_each(it, &server->outputs, link) {
			if (it != target && it->android_want_power != ROBOT_DPMS_OFF &&
					output_matches_fold_state(server, it)) {
				wlr_log(WLR_INFO,
					"Display %d (%s) want=%s deferred: keeping fold-matching display %d (%s) lit",
					target->display_id, robot_output_alias(target),
					robot_dpms_mode_to_str(mode),
					it->display_id, robot_output_alias(it));
				if (!it->wlr_output->enabled) {
					return activate_physical_output(server, it, it->android_want_power, rstr);
				}
				return true;
			}
		}
	}

	/* Fast idempotent no-op when target is already physically in requested mode */
	if (target->power_mode == mode && target->wlr_output->enabled) {
		if (mode == ROBOT_DPMS_ON) {
			robot_input_notify_activity(server);
		}
		return true;
	}

	return activate_physical_output(server, target, mode, rstr);
}

bool robot_output_set_display_brightness(struct robot_server *server, struct robot_output *target,
		double norm, int raw_override, int *out_raw, int *out_max, bool *out_deferred) {
	(void)server;
	if (!target || !target->backlight_dir[0]) {
		return false;
	}
	int max_b = read_sysfs_int(target->backlight_dir, "max_brightness", 15600);
	if (max_b <= 0) {
		max_b = 15600;
	}
	int raw = 0;
	if (raw_override >= 0) {
		raw = raw_override;
	} else {
		if (norm < 0.0) norm = 0.0;
		if (norm > 1.0) norm = 1.0;
		raw = (int)llround(norm * (double)max_b);
		if (norm > 0.0 && raw < 1) {
			raw = 1;
		}
	}
	if (raw < 0) raw = 0;
	if (raw > max_b) raw = max_b;

	bool is_doze = (target->power_mode == ROBOT_DPMS_DOZE) ||
		(target->power_mode == ROBOT_DPMS_OFF && target->android_want_power == ROBOT_DPMS_DOZE);
	if (raw > 0) {
		if (is_doze) {
			target->doze_brightness = raw;
		} else {
			target->saved_brightness = raw;
		}
	}

	/*
	 * Apply sysfs brightness immediately for both ON and DOZE (AOD) when the panel
	 * is enabled and not held dark for fold reveal, while deferring writes when
	 * OFF or waiting for the first post-switch frame.
	 */
	bool defer = target->pending_fold_reveal ||
		target->power_mode == ROBOT_DPMS_OFF ||
		!target->wlr_output || !target->wlr_output->enabled;
	if (!defer) {
		int bl_power = read_sysfs_int(target->backlight_dir, "bl_power", 0);
		if (bl_power != 0 && raw > 0) {
			write_sysfs_int(target->backlight_dir, "bl_power", 0);
		}
		write_sysfs_int(target->backlight_dir, "brightness", raw);
	}

	if (out_raw) *out_raw = raw;
	if (out_max) *out_max = max_b;
	if (out_deferred) *out_deferred = defer;
	return true;
}

void robot_output_set_display_control(struct robot_server *server,
		enum robot_display_control_mode mode, struct robot_ipc_client *owner,
		const char *reason) {
	enum robot_display_control_mode prev = server->display_control;
	server->display_control = mode;
	server->display_control_owner = (mode == ROBOT_DISPLAY_CTRL_ANDROID) ? owner : NULL;

	wlr_log(WLR_INFO, "Display control: %s -> %s (reason=%s)",
		robot_display_control_to_str(prev),
		robot_display_control_to_str(mode),
		reason ? reason : "ipc");

	if (mode == ROBOT_DISPLAY_CTRL_ANDROID && prev != ROBOT_DISPLAY_CTRL_ANDROID) {
		/* Seed Android's desired power state from current physical panel state */
		struct robot_output *out;
		wl_list_for_each(out, &server->outputs, link) {
			out->android_want_power = out->power_mode;
		}
	}

	if (mode == ROBOT_DISPLAY_CTRL_LOCAL && prev == ROBOT_DISPLAY_CTRL_ANDROID &&
			!server->shutting_down) {
		if (server->power_wake_watchdog) {
			wl_event_source_timer_update(server->power_wake_watchdog, 0);
		}
		/* Reclaim active Hall-selected screen cleanly so phone is never stuck dark */
		server->dpms_mode = ROBOT_DPMS_ON;
		robot_output_apply_active(server, true);
		robot_ipc_broadcast_dpms(server, ROBOT_DPMS_ON, reason ? reason : "fallback");
	}
}

void robot_output_on_client_disconnect(struct robot_server *server,
		struct robot_ipc_client *client) {
	if (!server || !client) {
		return;
	}
	if (server->display_control == ROBOT_DISPLAY_CTRL_ANDROID &&
			server->display_control_owner == client) {
		robot_output_set_display_control(server, ROBOT_DISPLAY_CTRL_LOCAL, NULL,
			"owner_disconnect");
	}
}

void robot_output_on_pinned_window_destroyed(struct robot_server *server) {
	if (!server || server->shutting_down ||
			server->display_control != ROBOT_DISPLAY_CTRL_ANDROID) {
		return;
	}
	if (!robot_window_find_pinned(server, 0) && !robot_window_find_pinned(server, 1)) {
		robot_output_set_display_control(server, ROBOT_DISPLAY_CTRL_LOCAL, NULL,
			"android_surfaces_gone");
	}
}

bool robot_output_set_dpms_mode(struct robot_server *server,
		enum robot_dpms_mode mode, const char *reason) {
	if (!server->active_output) {
		server->dpms_mode = mode;
		robot_ipc_broadcast_dpms(server, mode, reason ? reason : "ipc");
		return true;
	}
	if (mode == ROBOT_DPMS_OFF) {
		/* Global DPMS off clears desired power on all panels (no unintended promotion) */
		struct robot_output *out;
		wl_list_for_each(out, &server->outputs, link) {
			out->android_want_power = ROBOT_DPMS_OFF;
		}
	}
	return robot_output_set_display_power(server, server->active_output, mode, reason);
}

void robot_output_manager_update(struct robot_server *server) {
	if (!server->output_mgr) {
		return;
	}
	struct wlr_output_configuration_v1 *config = wlr_output_configuration_v1_create();
	if (!config) {
		return;
	}

	struct robot_output *out;
	wl_list_for_each(out, &server->outputs, link) {
		struct wlr_output_configuration_head_v1 *head =
			wlr_output_configuration_head_v1_create(config, out->wlr_output);
		if (!head) {
			continue;
		}
		struct wlr_box box = {0};
		wlr_output_layout_get_box(server->output_layout, out->wlr_output, &box);
		head->state.enabled = out->wlr_output->enabled;
		head->state.x = box.x;
		head->state.y = box.y;
		head->state.scale = out->wlr_output->scale;
		head->state.transform = out->wlr_output->transform;
	}
	wlr_output_manager_v1_set_configuration(server->output_mgr, config);
}

static void handle_output_frame(struct wl_listener *listener, void *data) {
	struct robot_output *out = wl_container_of(listener, out, frame);
	(void)data;

	if (!out->scene_output || !out->wlr_output->enabled) {
		return;
	}

	wlr_scene_output_commit(out->scene_output, NULL);

	/*
	 * Stale-buffer-proof frame-synced backlight reveal:
	 * - Dual-display pinned window (waydroid.display.0/1): wait for a BRAND-NEW commit
	 *   (commit_seq > reveal_wait_seq) matching target dimensions!
	 * - Legacy single-display window: wait for any app buffer matching target dimensions!
	 */
	if (out->pending_fold_reveal) {
		struct robot_window *pwin = robot_window_find_pinned(out->server, out->display_id);
		bool ready = false;
		if (pwin) {
			ready = (pwin->commit_seq > out->reveal_wait_seq) &&
				window_has_matching_frame(pwin, out->reveal_target_w, out->reveal_target_h);
		} else {
			ready = scene_has_matching_frame(out->server,
				out->reveal_target_w, out->reveal_target_h);
		}
		if (ready) {
			complete_fold_reveal(out, "frame_matched");
		}
	}

	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	wlr_scene_output_send_frame_done(out->scene_output, &now);
}

static void handle_output_request_state(struct wl_listener *listener, void *data) {
	struct robot_output *out = wl_container_of(listener, out, request_state);
	const struct wlr_output_event_request_state *event = data;

	wlr_output_commit_state(out->wlr_output, event->state);
	robot_layer_arrange(out->server);
	robot_xdg_arrange_all(out->server);
	robot_output_manager_update(out->server);
}

static void handle_output_destroy(struct wl_listener *listener, void *data) {
	struct robot_output *out = wl_container_of(listener, out, destroy);
	struct robot_server *server = out->server;
	(void)data;

	wl_list_remove(&out->frame.link);
	wl_list_remove(&out->request_state.link);
	wl_list_remove(&out->destroy.link);
	wl_list_remove(&out->link);

	struct robot_layer_surface *rl;
	wl_list_for_each(rl, &server->layer_surfaces, link) {
		if (rl->last_output == out->wlr_output) {
			rl->last_output = NULL;
		}
		if (rl->layer_surface && rl->layer_surface->output == out->wlr_output) {
			rl->layer_surface->output = NULL;
		}
	}

	robot_input_cancel_all_touches(server);
	detach_output_from_layout(server, out);

	bool was_active = (server->active_output == out);
	if (was_active) {
		server->active_output = NULL;
	}
	free(out);

	if (was_active && !server->shutting_down) {
		robot_output_apply_active(server, true);
	}
}

static void handle_new_output(struct wl_listener *listener, void *data) {
	struct robot_server *server = wl_container_of(listener, server, new_output);
	struct wlr_output *wlr_output = data;

	if (!wlr_output_init_render(wlr_output, server->allocator, server->renderer)) {
		wlr_log(WLR_ERROR, "Failed to initialize render for output %s",
			wlr_output->name ? wlr_output->name : "?");
		return;
	}

	struct robot_output *out = calloc(1, sizeof(*out));
	if (!out) {
		return;
	}
	out->server = server;
	out->wlr_output = wlr_output;
	wlr_output->data = out;

	configure_blanc_profile(out);

	out->frame.notify = handle_output_frame;
	wl_signal_add(&wlr_output->events.frame, &out->frame);
	out->request_state.notify = handle_output_request_state;
	wl_signal_add(&wlr_output->events.request_state, &out->request_state);
	out->destroy.notify = handle_output_destroy;
	wl_signal_add(&wlr_output->events.destroy, &out->destroy);

	wl_list_insert(&server->outputs, &out->link);

	wlr_log(WLR_INFO, "Discovered output %s (role=%d, scale=%.2f, transform=%s)",
		wlr_output->name ? wlr_output->name : "?",
		out->role, out->configured_scale,
		robot_transform_to_str(out->configured_transform));

	if (server->active_output != NULL || out->role == ROBOT_OUTPUT_GENERIC) {
		robot_output_apply_active(server, true);
	}
}

static void apply_output_mgr_config(struct robot_server *server,
		struct wlr_output_configuration_v1 *config, bool test_only) {
	size_t states_len = 0;
	struct wlr_backend_output_state *states =
		wlr_output_configuration_v1_build_state(config, &states_len);
	if (!states) {
		wlr_output_configuration_v1_send_failed(config);
		wlr_output_configuration_v1_destroy(config);
		return;
	}

	bool ok = test_only
		? wlr_backend_test(server->backend, states, states_len)
		: wlr_backend_commit(server->backend, states, states_len);

	if (ok && !test_only) {
		struct wlr_output_configuration_head_v1 *head;
		wl_list_for_each(head, &config->heads, link) {
			struct robot_output *out = head->state.output->data;
			if (!out) continue;
			out->configured_scale = head->state.scale;
			out->configured_transform = head->state.transform;
			if (head->state.enabled) {
				attach_output_to_layout(server, out);
				server->active_output = out;
			} else {
				detach_output_from_layout(server, out);
			}
		}
		robot_input_cancel_all_touches(server);
		robot_input_remap_touch_devices(server);
		robot_layer_arrange(server);
		robot_xdg_arrange_all(server);
		robot_output_manager_update(server);
		robot_ipc_broadcast_fold(server);
	}

	for (size_t i = 0; i < states_len; i++) {
		wlr_output_state_finish(&states[i].base);
	}
	free(states);

	if (ok) {
		wlr_output_configuration_v1_send_succeeded(config);
	} else {
		wlr_output_configuration_v1_send_failed(config);
	}
	wlr_output_configuration_v1_destroy(config);
}

static void handle_output_mgr_apply(struct wl_listener *listener, void *data) {
	struct robot_server *server = wl_container_of(listener, server, output_mgr_apply);
	apply_output_mgr_config(server, data, false);
}

static void handle_output_mgr_test(struct wl_listener *listener, void *data) {
	struct robot_server *server = wl_container_of(listener, server, output_mgr_test);
	apply_output_mgr_config(server, data, true);
}

static void handle_output_power_set_mode(struct wl_listener *listener, void *data) {
	struct robot_server *server = wl_container_of(listener, server, output_power_set_mode);
	struct wlr_output_power_v1_set_mode_event *event = data;
	enum robot_dpms_mode mode = (event->mode == ZWLR_OUTPUT_POWER_V1_MODE_ON)
		? ROBOT_DPMS_ON : ROBOT_DPMS_OFF;
	robot_output_set_dpms_mode(server, mode, "ipc");
}

static void handle_output_layout_change(struct wl_listener *listener, void *data) {
	struct robot_server *server = wl_container_of(listener, server, output_layout_change);
	(void)data;
	robot_output_manager_update(server);
}

struct headless_add_ctx {
	int width;
	int height;
	bool added;
};

static void add_headless_output_cb(struct wlr_backend *backend, void *data) {
	struct headless_add_ctx *ctx = data;
	if (!ctx->added && wlr_backend_is_headless(backend)) {
		if (wlr_headless_add_output(backend, ctx->width, ctx->height)) {
			ctx->added = true;
		}
	}
}

void robot_output_ensure_headless(struct robot_server *server, int width, int height) {
	struct headless_add_ctx ctx = {.width = width, .height = height, .added = false};
	if (wlr_backend_is_multi(server->backend)) {
		wlr_multi_for_each_backend(server->backend, add_headless_output_cb, &ctx);
	} else {
		add_headless_output_cb(server->backend, &ctx);
	}
}

void robot_output_init(struct robot_server *server) {
	server->new_output.notify = handle_new_output;
	wl_signal_add(&server->backend->events.new_output, &server->new_output);

	server->output_layout_change.notify = handle_output_layout_change;
	wl_signal_add(&server->output_layout->events.change, &server->output_layout_change);

	server->output_mgr = wlr_output_manager_v1_create(server->wl_display);
	server->output_mgr_apply.notify = handle_output_mgr_apply;
	wl_signal_add(&server->output_mgr->events.apply, &server->output_mgr_apply);
	server->output_mgr_test.notify = handle_output_mgr_test;
	wl_signal_add(&server->output_mgr->events.test, &server->output_mgr_test);

	server->output_power_mgr = wlr_output_power_manager_v1_create(server->wl_display);
	server->output_power_set_mode.notify = handle_output_power_set_mode;
	wl_signal_add(&server->output_power_mgr->events.set_mode, &server->output_power_set_mode);

	server->fold_reveal_timer = wl_event_loop_add_timer(
		server->event_loop, handle_fold_reveal_timeout, server);
	server->power_wake_watchdog = wl_event_loop_add_timer(
		server->event_loop, handle_power_wake_watchdog, server);
}

void robot_output_finish(struct robot_server *server) {
	if (server->fold_reveal_timer) {
		wl_event_source_remove(server->fold_reveal_timer);
		server->fold_reveal_timer = NULL;
	}
	if (server->power_wake_watchdog) {
		wl_event_source_remove(server->power_wake_watchdog);
		server->power_wake_watchdog = NULL;
	}
	wl_list_remove(&server->new_output.link);
	wl_list_remove(&server->output_layout_change.link);
	wl_list_remove(&server->output_mgr_apply.link);
	wl_list_remove(&server->output_mgr_test.link);
	wl_list_remove(&server->output_power_set_mode.link);
}
