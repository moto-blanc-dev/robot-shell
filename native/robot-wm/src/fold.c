#include "robot_wm.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef SW_MACHINE_COVER
#define SW_MACHINE_COVER 0x10
#endif

static bool bit_is_set(const uint8_t *bits, size_t len, unsigned int bit) {
	size_t idx = bit / 8;
	return idx < len && (bits[idx] & (1U << (bit % 8))) != 0;
}

static char *trim_whitespace(char *s) {
	while (*s && isspace((unsigned char)*s)) {
		s++;
	}
	size_t len = strlen(s);
	while (len > 0 && isspace((unsigned char)s[len - 1])) {
		s[--len] = '\0';
	}
	if (len >= 2 && ((s[0] == '"' && s[len - 1] == '"') ||
			(s[0] == '\'' && s[len - 1] == '\''))) {
		s[len - 1] = '\0';
		s++;
	}
	return s;
}

void robot_fold_reload_config(struct robot_server *server) {
	struct robot_fold_config *cfg = &server->fold.cfg;
	cfg->fold_action = ROBOT_FOLD_ACTION_CONTINUE;
	cfg->unfold_wake = true;
	cfg->debounce_ms = 60;
	cfg->sensor_mode = ROBOT_SENSOR_ANY;

	struct stat st;
	if (stat(ROBOT_WM_DEFAULT_FOLD_CONF, &st) == 0) {
		server->fold.conf_mtime = st.st_mtime;
	} else {
		server->fold.conf_mtime = 0;
	}

	FILE *f = fopen(ROBOT_WM_DEFAULT_FOLD_CONF, "r");
	if (!f) {
		wlr_log(WLR_DEBUG, "No %s found, using default fold config",
			ROBOT_WM_DEFAULT_FOLD_CONF);
		return;
	}

	char line[256];
	while (fgets(line, sizeof(line), f)) {
		char *p = trim_whitespace(line);
		if (!p[0] || p[0] == '#') {
			continue;
		}
		char *eq = strchr(p, '=');
		if (!eq) {
			continue;
		}
		*eq = '\0';
		char *key = trim_whitespace(p);
		char *val = trim_whitespace(eq + 1);

		if (strcmp(key, "FOLD_ACTION") == 0) {
			if (strcasecmp(val, "sleep") == 0) {
				cfg->fold_action = ROBOT_FOLD_ACTION_SLEEP;
			} else if (strcasecmp(val, "lock") == 0) {
				cfg->fold_action = ROBOT_FOLD_ACTION_LOCK;
			} else {
				cfg->fold_action = ROBOT_FOLD_ACTION_CONTINUE;
			}
		} else if (strcmp(key, "UNFOLD_WAKE") == 0) {
			cfg->unfold_wake = (strcmp(val, "1") == 0 || strcasecmp(val, "true") == 0);
		} else if (strcmp(key, "DEBOUNCE_MS") == 0) {
			int ms = atoi(val);
			cfg->debounce_ms = ms < 20 ? 20 : (ms > 2000 ? 2000 : ms);
		} else if (strcmp(key, "FOLD_SENSOR_MODE") == 0) {
			if (strcasecmp(val, "both") == 0) {
				cfg->sensor_mode = ROBOT_SENSOR_BOTH;
			} else if (strcasecmp(val, "primary") == 0) {
				cfg->sensor_mode = ROBOT_SENSOR_PRIMARY;
			} else if (strcasecmp(val, "secondary") == 0) {
				cfg->sensor_mode = ROBOT_SENSOR_SECONDARY;
			} else {
				cfg->sensor_mode = ROBOT_SENSOR_ANY;
			}
		}
	}
	fclose(f);

	wlr_log(WLR_INFO, "Loaded %s: action=%d unfold_wake=%d debounce_ms=%d sensor_mode=%d",
		ROBOT_WM_DEFAULT_FOLD_CONF, cfg->fold_action, cfg->unfold_wake,
		cfg->debounce_ms, cfg->sensor_mode);
}

static void maybe_reload_fold_config(struct robot_server *server) {
	struct stat st;
	if (stat(ROBOT_WM_DEFAULT_FOLD_CONF, &st) == 0) {
		if (st.st_mtime != server->fold.conf_mtime) {
			robot_fold_reload_config(server);
		}
	} else if (server->fold.conf_mtime != 0) {
		robot_fold_reload_config(server);
	}
}

static bool eval_folded_state(const struct robot_fold_state *f) {
	switch (f->cfg.sensor_mode) {
	case ROBOT_SENSOR_PRIMARY:
		if (f->has_lid) {
			return f->hall_lid;
		}
		break;
	case ROBOT_SENSOR_SECONDARY:
		if (f->has_cover) {
			return f->hall_cover;
		}
		break;
	case ROBOT_SENSOR_BOTH:
		if (f->has_lid && f->has_cover) {
			return f->hall_lid && f->hall_cover;
		}
		break;
	case ROBOT_SENSOR_ANY:
	default:
		break;
	}
	return f->hall_lid || f->hall_cover;
}

static void query_evdev_switches(struct robot_fold_state *f) {
	if (f->evdev_fd < 0) {
		return;
	}
	uint8_t sw_state[8] = {0};
	if (ioctl(f->evdev_fd, EVIOCGSW(sizeof(sw_state)), sw_state) < 0) {
		return;
	}
	if (f->has_lid) {
		f->hall_lid = bit_is_set(sw_state, sizeof(sw_state), SW_LID);
	}
	if (f->has_cover) {
		f->hall_cover = bit_is_set(sw_state, sizeof(sw_state), SW_MACHINE_COVER);
	}
}

static void apply_fold_transition(struct robot_server *server, bool new_folded) {
	if (server->fold.mode != ROBOT_FOLD_MODE_AUTO) {
		return;
	}
	bool prev_folded = server->fold.folded;
	server->fold.folded = new_folded;

	if (prev_folded == new_folded) {
		return;
	}

	/*
	 * In Android display_control mode, Android DeviceStateManager + LogicalDisplayMapper
	 * owns panel switching via display_power: push Hall FOLD_STATE/fold_changed
	 * immediately (<1ms) WITHOUT robot-wm autonomously toggling DRM panels.
	 * Arm a 1200ms safety-net fallback timer so if Android fails to react (e.g. during
	 * boot, SystemUI restart, or sensor HAL delay), robot-wm still switches the active panel.
	 */
	if (server->display_control == ROBOT_DISPLAY_CTRL_ANDROID) {
		wlr_log(WLR_INFO,
			"Fold sensor (display_control=android): %s -> %s (SW_LID=%d SW_MACHINE_COVER=%d)",
			prev_folded ? "FOLDED" : "UNFOLDED",
			new_folded ? "FOLDED" : "UNFOLDED",
			server->fold.hall_lid, server->fold.hall_cover);
		robot_input_cancel_all_touches(server);
		robot_ipc_broadcast_fold(server);
		wl_display_flush_clients(server->wl_display);
		if (server->fold.fallback_timer) {
			wl_event_source_timer_update(server->fold.fallback_timer, 1200);
		}
		return;
	}

	/*
	 * Local fallback mode: resolve target DPMS state ONCE before switching outputs so we never:
	 * 1) run a redundant second DRM/layout/configure pass, or
	 * 2) flash DSI-1 ON only to immediately turn it OFF on FOLD_ACTION=sleep|lock.
	 */
	enum robot_dpms_mode prev_dpms = server->dpms_mode;
	enum robot_dpms_mode target_dpms = prev_dpms;
	const char *reason = new_folded ? "fold" : "unfold";

	if (new_folded) {
		switch (server->fold.cfg.fold_action) {
		case ROBOT_FOLD_ACTION_LOCK:
		case ROBOT_FOLD_ACTION_SLEEP:
			target_dpms = ROBOT_DPMS_OFF;
			break;
		case ROBOT_FOLD_ACTION_CONTINUE:
		default:
			/* Preserve current DPMS state (stay lit if lit, stay off if sleeping) */
			break;
		}
	} else {
		if (server->fold.cfg.unfold_wake) {
			target_dpms = ROBOT_DPMS_ON;
		}
	}

	wlr_log(WLR_INFO, "Fold transition: %s -> %s (SW_LID=%d SW_MACHINE_COVER=%d dpms=%s->%s)",
		prev_folded ? "FOLDED" : "UNFOLDED",
		new_folded ? "FOLDED" : "UNFOLDED",
		server->fold.hall_lid, server->fold.hall_cover,
		robot_dpms_mode_to_str(prev_dpms),
		robot_dpms_mode_to_str(target_dpms));

	server->dpms_mode = target_dpms;
	robot_output_apply_active(server, true);

	if (target_dpms == ROBOT_DPMS_ON) {
		robot_input_notify_activity(server);
	}
	if (prev_dpms != target_dpms) {
		robot_ipc_broadcast_dpms(server, target_dpms, reason);
	}
}

static int handle_fold_debounce_timer(void *data) {
	struct robot_server *server = data;
	maybe_reload_fold_config(server);
	query_evdev_switches(&server->fold);

	bool actual_folded = eval_folded_state(&server->fold);
	wlr_log(WLR_INFO, "Post-debounce Hall state: SW_LID=%d SW_MACHINE_COVER=%d -> %s",
		server->fold.hall_lid, server->fold.hall_cover,
		actual_folded ? "FOLDED" : "UNFOLDED");
	apply_fold_transition(server, actual_folded);
	return 0;
}

static void schedule_fold_debounce(struct robot_server *server) {
	if (!server->fold.debounce_timer) {
		return;
	}
	int ms = server->fold.cfg.debounce_ms > 0 ? server->fold.cfg.debounce_ms : 60;
	wl_event_source_timer_update(server->fold.debounce_timer, ms);
}

static int handle_evdev_readable(int fd, uint32_t mask, void *data) {
	struct robot_server *server = data;
	if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
		wlr_log(WLR_ERROR, "Fold Hall evdev fd error/hangup");
		if (server->fold.evdev_source) {
			wl_event_source_remove(server->fold.evdev_source);
			server->fold.evdev_source = NULL;
		}
		close(server->fold.evdev_fd);
		server->fold.evdev_fd = -1;
		return 0;
	}

	struct input_event evs[32];
	ssize_t n = read(fd, evs, sizeof(evs));
	if (n <= 0) {
		return 0;
	}
	size_t count = (size_t)n / sizeof(evs[0]);
	bool trigger = false;
	for (size_t i = 0; i < count; i++) {
		if (evs[i].type == EV_SW &&
				(evs[i].code == SW_LID || evs[i].code == SW_MACHINE_COVER)) {
			if (evs[i].code == SW_LID) {
				server->fold.hall_lid = (evs[i].value != 0);
			} else if (evs[i].code == SW_MACHINE_COVER) {
				server->fold.hall_cover = (evs[i].value != 0);
			}
			wlr_log(WLR_DEBUG, "Hall evdev event: code=0x%02x val=%d",
				evs[i].code, evs[i].value);
			trigger = true;
		}
	}
	if (trigger) {
		schedule_fold_debounce(server);
	}
	return 0;
}

static bool try_open_fold_evdev(struct robot_server *server, const char *path) {
	int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		return false;
	}

	uint8_t ev_bits[8] = {0};
	uint8_t sw_bits[8] = {0};
	if (ioctl(fd, EVIOCGBIT(0, sizeof(ev_bits)), ev_bits) < 0 ||
			!bit_is_set(ev_bits, sizeof(ev_bits), EV_SW)) {
		close(fd);
		return false;
	}
	if (ioctl(fd, EVIOCGBIT(EV_SW, sizeof(sw_bits)), sw_bits) < 0) {
		close(fd);
		return false;
	}

	bool has_lid = bit_is_set(sw_bits, sizeof(sw_bits), SW_LID);
	bool has_cover = bit_is_set(sw_bits, sizeof(sw_bits), SW_MACHINE_COVER);
	if (!has_lid && !has_cover) {
		close(fd);
		return false;
	}

	char name[128] = "unknown";
	ioctl(fd, EVIOCGNAME(sizeof(name)), name);
	name[sizeof(name) - 1] = '\0';

	server->fold.evdev_fd = fd;
	server->fold.has_lid = has_lid;
	server->fold.has_cover = has_cover;

	query_evdev_switches(&server->fold);
	server->fold.folded = eval_folded_state(&server->fold);

	server->fold.evdev_source = wl_event_loop_add_fd(
		server->event_loop, fd, WL_EVENT_READABLE, handle_evdev_readable, server);

	wlr_log(WLR_INFO,
		"Opened dual Hall switch %s (%s): SW_LID=%d(has=%d) SW_MACHINE_COVER=%d(has=%d) -> initial=%s",
		path, name, server->fold.hall_lid, has_lid,
		server->fold.hall_cover, has_cover,
		server->fold.folded ? "FOLDED" : "UNFOLDED");
	return true;
}

static void probe_fold_evdev(struct robot_server *server) {
	if (server->headless_mode) {
		return;
	}
	if (try_open_fold_evdev(server, "/dev/input/by-path/platform-gpio-keys-event")) {
		return;
	}

	DIR *dir = opendir("/dev/input");
	if (!dir) {
		return;
	}
	struct dirent *ent;
	while ((ent = readdir(dir)) != NULL) {
		if (strncmp(ent->d_name, "event", 5) != 0) {
			continue;
		}
		char path[512];
		snprintf(path, sizeof(path), "/dev/input/%s", ent->d_name);
		if (try_open_fold_evdev(server, path)) {
			break;
		}
	}
	closedir(dir);
}

void robot_fold_handle_switch_toggle(struct robot_server *server,
		enum wlr_switch_type type, enum wlr_switch_state state) {
	if (type != WLR_SWITCH_TYPE_LID) {
		return;
	}
	/* If direct evdev fd is open, it already receives both SW_LID and SW_MACHINE_COVER */
	if (server->fold.evdev_fd >= 0) {
		return;
	}
	server->fold.has_lid = true;
	server->fold.hall_lid = (state == WLR_SWITCH_STATE_ON);
	wlr_log(WLR_INFO, "libinput wlr_switch SW_LID -> %d", server->fold.hall_lid);
	schedule_fold_debounce(server);
}

bool robot_fold_set_override(struct robot_server *server, enum robot_fold_mode mode) {
	server->fold.mode = mode;
	if (mode == ROBOT_FOLD_MODE_AUTO) {
		query_evdev_switches(&server->fold);
		server->fold.folded = eval_folded_state(&server->fold);
	} else if (mode == ROBOT_FOLD_MODE_OUTER) {
		server->fold.folded = true;
	} else if (mode == ROBOT_FOLD_MODE_INNER) {
		server->fold.folded = false;
	}
	wlr_log(WLR_INFO, "Fold override set to %s (folded=%d)",
		robot_fold_mode_to_str(mode), server->fold.folded);
	robot_output_apply_active(server, true);
	return true;
}

static int handle_fold_fallback_timer(void *data) {
	struct robot_server *server = data;
	if (server->display_control != ROBOT_DISPLAY_CTRL_ANDROID ||
			server->fold.mode != ROBOT_FOLD_MODE_AUTO) {
		return 0;
	}
	enum robot_output_role want_role =
		server->fold.folded ? ROBOT_OUTPUT_OUTER : ROBOT_OUTPUT_INNER;
	struct robot_output *target = robot_output_find_by_role(server, want_role);
	if (!target || !target->wlr_output) {
		return 0;
	}
	if (server->active_output == target && target->wlr_output->enabled) {
		return 0;
	}
	/* Respect sleep when folding to sleep/lock and already OFF; wake on unfold if configured */
	if (server->dpms_mode != ROBOT_DPMS_ON) {
		if (!server->fold.folded && server->fold.cfg.unfold_wake) {
			server->dpms_mode = ROBOT_DPMS_ON;
		} else if (server->dpms_mode == ROBOT_DPMS_OFF) {
			return 0;
		}
	}
	wlr_log(WLR_INFO,
		"Android did not switch display within 1200ms after fold -> fallback switching to %s",
		target->wlr_output->name ? target->wlr_output->name : "?");
	robot_output_apply_active(server, true);
	return 0;
}

void robot_fold_init(struct robot_server *server) {
	server->fold.mode = ROBOT_FOLD_MODE_AUTO;
	server->fold.folded = false;
	server->fold.evdev_fd = -1;
	robot_fold_reload_config(server);
	server->fold.debounce_timer = wl_event_loop_add_timer(
		server->event_loop, handle_fold_debounce_timer, server);
	server->fold.fallback_timer = wl_event_loop_add_timer(
		server->event_loop, handle_fold_fallback_timer, server);
	probe_fold_evdev(server);
}

void robot_fold_finish(struct robot_server *server) {
	if (server->fold.fallback_timer) {
		wl_event_source_remove(server->fold.fallback_timer);
		server->fold.fallback_timer = NULL;
	}
	if (server->fold.debounce_timer) {
		wl_event_source_remove(server->fold.debounce_timer);
		server->fold.debounce_timer = NULL;
	}
	if (server->fold.evdev_source) {
		wl_event_source_remove(server->fold.evdev_source);
		server->fold.evdev_source = NULL;
	}
	if (server->fold.evdev_fd >= 0) {
		close(server->fold.evdev_fd);
		server->fold.evdev_fd = -1;
	}
}
