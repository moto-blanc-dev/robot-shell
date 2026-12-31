#include "robot_wm.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <json-c/json.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static void destroy_ipc_client(struct robot_ipc_client *client) {
	struct robot_server *server = client->server;
	if (client->read_source) {
		wl_event_source_remove(client->read_source);
		client->read_source = NULL;
	}
	if (client->fd >= 0) {
		close(client->fd);
		client->fd = -1;
	}
	wl_list_remove(&client->link);
	robot_output_on_client_disconnect(server, client);
	free(client);
}

static bool send_line_to_client(struct robot_ipc_client *client, const char *line) {
	size_t len = strlen(line);
	char *buf = malloc(len + 2);
	if (!buf) {
		return false;
	}
	memcpy(buf, line, len);
	buf[len] = '\n';
	buf[len + 1] = '\0';

	size_t total = len + 1;
	size_t sent = 0;
	while (sent < total) {
		ssize_t n = send(client->fd, buf + sent, total - sent, MSG_NOSIGNAL);
		if (n < 0) {
			if (errno == EINTR) continue;
			free(buf);
			return false;
		}
		if (n == 0) {
			free(buf);
			return false;
		}
		sent += (size_t)n;
	}
	free(buf);
	return true;
}

static void send_json_obj(struct robot_ipc_client *client, struct json_object *obj) {
	const char *s = json_object_to_json_string_ext(obj, JSON_C_TO_STRING_PLAIN);
	if (s && !send_line_to_client(client, s)) {
		destroy_ipc_client(client);
	}
}

static struct robot_output *fold_target_output(struct robot_server *server) {
	/*
	 * In display_control=android mode, the Hall sensor updates server->fold.folded
	 * BEFORE Android calls display_power to switch server->active_output; report the
	 * Hall-selected target output's geometry/cutout in fold_changed so consumers
	 * always see consistent folded/active_output/width/height/cutout!
	 */
	if (server->display_control == ROBOT_DISPLAY_CTRL_ANDROID) {
		struct robot_output *outer = robot_output_find_by_role(server, ROBOT_OUTPUT_OUTER);
		struct robot_output *inner = robot_output_find_by_role(server, ROBOT_OUTPUT_INNER);
		if (outer && inner) {
			return server->fold.folded ? outer : inner;
		}
	}
	return server->active_output;
}

static void format_fold_state_text(struct robot_server *server, char *buf, size_t len) {
	struct robot_output *out = fold_target_output(server);
	int ow = 0, oh = 0;
	int refresh = 0;
	float scale = 1.0f;
	const char *out_name = "NONE";
	struct robot_cutout c = {0, 0, 0, 0};

	if (out && out->wlr_output) {
		robot_output_get_target_size(out, &ow, &oh, &refresh);
		scale = out->wlr_output->scale > 0.0f ? out->wlr_output->scale : out->configured_scale;
		out_name = out->wlr_output->name ? out->wlr_output->name : "NONE";
		c = out->cutout;
	}
	snprintf(buf, len, "FOLD_STATE %s %d %d %d %d,%d,%d,%d %s %.2f",
		server->fold.folded ? "folded" : "unfolded",
		ow, oh, refresh, c.x, c.y, c.w, c.h, out_name, scale);
}

static struct json_object *build_fold_object(struct robot_server *server, bool include_event) {
	struct json_object *obj = json_object_new_object();
	if (include_event) {
		json_object_object_add(obj, "event", json_object_new_string("fold_changed"));
	}

	struct robot_output *out = fold_target_output(server);
	int ow = 0, oh = 0, lw = 0, lh = 0;
	float scale = 1.0f;
	int refresh = 0;
	const char *out_name = "";
	const char *transform = "normal";
	struct robot_cutout cutout = {0, 0, 0, 0};

	if (out && out->wlr_output) {
		robot_output_get_target_size(out, &ow, &oh, &refresh);
		robot_output_get_logical_size(out, &lw, &lh);
		scale = out->wlr_output->scale > 0.0f ? out->wlr_output->scale : out->configured_scale;
		out_name = out->wlr_output->name ? out->wlr_output->name : "";
		transform = robot_transform_to_str(out->wlr_output->enabled
			? out->wlr_output->transform : out->configured_transform);
		cutout = out->cutout;
	}

	json_object_object_add(obj, "folded", json_object_new_boolean(server->fold.folded));
	json_object_object_add(obj, "state",
		json_object_new_string(server->fold.folded ? "folded" : "unfolded"));
	json_object_object_add(obj, "fold_mode",
		json_object_new_string(robot_fold_mode_to_str(server->fold.mode)));
	json_object_object_add(obj, "active_output", json_object_new_string(out_name));
	json_object_object_add(obj, "width", json_object_new_int(ow));
	json_object_object_add(obj, "height", json_object_new_int(oh));
	json_object_object_add(obj, "logical_width", json_object_new_int(lw));
	json_object_object_add(obj, "logical_height", json_object_new_int(lh));
	json_object_object_add(obj, "scale", json_object_new_double((double)scale));
	json_object_object_add(obj, "refresh_mhz", json_object_new_int(refresh));
	json_object_object_add(obj, "transform", json_object_new_string(transform));

	struct json_object *cobj = json_object_new_object();
	json_object_object_add(cobj, "x", json_object_new_int(cutout.x));
	json_object_object_add(cobj, "y", json_object_new_int(cutout.y));
	json_object_object_add(cobj, "w", json_object_new_int(cutout.w));
	json_object_object_add(cobj, "h", json_object_new_int(cutout.h));
	json_object_object_add(obj, "cutout", cobj);

	json_object_object_add(obj, "hall_lid", json_object_new_boolean(server->fold.hall_lid));
	json_object_object_add(obj, "hall_cover", json_object_new_boolean(server->fold.hall_cover));
	return obj;
}

static struct json_object *build_windows_array(struct robot_server *server) {
	struct json_object *arr = json_object_new_array();
	struct robot_window *win;
	wl_list_for_each(win, &server->windows, link) {
		if (!win->mapped) {
			continue;
		}
		struct json_object *wobj = json_object_new_object();
		json_object_object_add(wobj, "id", json_object_new_int64((int64_t)win->id));
		json_object_object_add(wobj, "app_id", json_object_new_string(
			win->xdg_toplevel->app_id ? win->xdg_toplevel->app_id : ""));
		json_object_object_add(wobj, "title", json_object_new_string(
			win->xdg_toplevel->title ? win->xdg_toplevel->title : ""));
		json_object_object_add(wobj, "pid", json_object_new_int((int)win->pid));
		json_object_object_add(wobj, "is_android", json_object_new_boolean(win->is_android));
		json_object_object_add(wobj, "pinned_display_id", json_object_new_int(win->pinned_display_id));
		json_object_object_add(wobj, "focused",
			json_object_new_boolean(server->focused_window == win));
		json_object_object_add(wobj, "fullscreen",
			json_object_new_boolean(win->fullscreen || win->is_android));
		json_object_array_add(arr, wobj);
	}
	return arr;
}

static struct json_object *build_outputs_array(struct robot_server *server) {
	struct json_object *arr = json_object_new_array();
	struct robot_output *out;
	wl_list_for_each(out, &server->outputs, link) {
		int ow = 0, oh = 0;
		robot_output_get_oriented_size(out, &ow, &oh);
		struct json_object *o = json_object_new_object();
		json_object_object_add(o, "name", json_object_new_string(
			out->wlr_output->name ? out->wlr_output->name : ""));
		json_object_object_add(o, "display_id", json_object_new_int(out->display_id));
		json_object_object_add(o, "alias", json_object_new_string(robot_output_alias(out)));
		json_object_object_add(o, "power_mode",
			json_object_new_string(robot_dpms_mode_to_str(out->power_mode)));
		json_object_object_add(o, "android_want_power",
			json_object_new_string(robot_dpms_mode_to_str(out->android_want_power)));
		json_object_object_add(o, "layout_x", json_object_new_int(out->layout_x));
		json_object_object_add(o, "layout_y", json_object_new_int(out->layout_y));
		json_object_object_add(o, "enabled",
			json_object_new_boolean(out->wlr_output->enabled));
		json_object_object_add(o, "width", json_object_new_int(ow));
		json_object_object_add(o, "height", json_object_new_int(oh));
		json_object_object_add(o, "scale", json_object_new_double(
			(double)(out->wlr_output->scale > 0.0f ? out->wlr_output->scale : out->configured_scale)));
		json_object_object_add(o, "transform",
			json_object_new_string(robot_transform_to_str(out->wlr_output->transform)));
		json_object_object_add(o, "refresh_mhz",
			json_object_new_int(out->wlr_output->refresh));
		json_object_array_add(arr, o);
	}
	return arr;
}

static void broadcast_dual(struct robot_server *server, struct json_object *jobj,
		const char *text_line) {
	const char *js = jobj ? json_object_to_json_string_ext(jobj, JSON_C_TO_STRING_PLAIN) : NULL;
	struct robot_ipc_client *client, *tmp;
	wl_list_for_each_safe(client, tmp, &server->ipc_clients, link) {
		const char *line = (client->fmt == ROBOT_IPC_FMT_TEXT) ? text_line : js;
		if (line && !send_line_to_client(client, line)) {
			destroy_ipc_client(client);
		}
	}
}

/* --- Public Broadcasts --- */

void robot_ipc_broadcast_fold(struct robot_server *server) {
	struct json_object *obj = build_fold_object(server, true);
	char text[256];
	format_fold_state_text(server, text, sizeof(text));
	broadcast_dual(server, obj, text);
	json_object_put(obj);
}

void robot_ipc_broadcast_dpms(struct robot_server *server, enum robot_dpms_mode mode,
		const char *reason) {
	const char *mstr = robot_dpms_mode_to_str(mode);
	const char *rstr = reason ? reason : "ipc";
	struct json_object *obj = json_object_new_object();
	json_object_object_add(obj, "event", json_object_new_string("dpms_changed"));
	json_object_object_add(obj, "mode", json_object_new_string(mstr));
	json_object_object_add(obj, "on", json_object_new_boolean(mode != ROBOT_DPMS_OFF));
	json_object_object_add(obj, "reason", json_object_new_string(rstr));

	char text[128];
	snprintf(text, sizeof(text), "DPMS %s %s", mstr, rstr);
	broadcast_dual(server, obj, text);
	json_object_put(obj);
}

static const char *panel_power_str(struct robot_server *server, int display_id) {
	struct robot_output *out = robot_output_find_by_display_id(server, display_id);
	if (!out) {
		return "off";
	}
	return robot_dpms_mode_to_str(out->power_mode);
}

static struct json_object *build_display_power_obj(struct robot_server *server,
		struct robot_output *out, enum robot_dpms_mode mode, const char *reason) {
	const char *mstr = robot_dpms_mode_to_str(mode);
	const char *rstr = reason ? reason : "ipc";
	const char *alias = robot_output_alias(out);
	const char *oname = (out && out->wlr_output && out->wlr_output->name)
		? out->wlr_output->name : "";

	struct json_object *obj = json_object_new_object();
	json_object_object_add(obj, "event", json_object_new_string("display_power_changed"));
	json_object_object_add(obj, "id", json_object_new_int(out ? out->display_id : -1));
	json_object_object_add(obj, "display", json_object_new_string(alias));
	json_object_object_add(obj, "output", json_object_new_string(oname));
	json_object_object_add(obj, "mode", json_object_new_string(mstr));
	json_object_object_add(obj, "inner", json_object_new_string(panel_power_str(server, 0)));
	json_object_object_add(obj, "outer", json_object_new_string(panel_power_str(server, 1)));
	json_object_object_add(obj, "reason", json_object_new_string(rstr));
	return obj;
}

void robot_ipc_broadcast_display_power(struct robot_server *server, struct robot_output *out,
		enum robot_dpms_mode mode, const char *reason) {
	if (!out || !out->wlr_output) {
		return;
	}
	const char *mstr = robot_dpms_mode_to_str(mode);
	const char *alias = robot_output_alias(out);
	const char *oname = out->wlr_output->name ? out->wlr_output->name : "NONE";

	struct json_object *obj = build_display_power_obj(server, out, mode, reason);
	char text[160];
	snprintf(text, sizeof(text), "DISPLAY_POWER %d %s %s %s",
		out->display_id, alias, oname[0] ? oname : "NONE", mstr);
	broadcast_dual(server, obj, text);
	json_object_put(obj);
}

void robot_ipc_broadcast_hw_key(struct robot_server *server, const char *key,
		const char *action, uint32_t keycode, uint64_t timestamp_ms) {
	const char *kstr = key ? key : "";
	const char *astr = action ? action : "";
	struct json_object *obj = json_object_new_object();
	json_object_object_add(obj, "event", json_object_new_string("hw_key"));
	json_object_object_add(obj, "key", json_object_new_string(kstr));
	json_object_object_add(obj, "action", json_object_new_string(astr));
	json_object_object_add(obj, "keycode", json_object_new_int((int)keycode));
	json_object_object_add(obj, "timestamp_ms", json_object_new_int64((int64_t)timestamp_ms));

	char text[128];
	snprintf(text, sizeof(text), "HW_KEY %s %s %u %llu",
		kstr, astr, keycode, (unsigned long long)timestamp_ms);
	broadcast_dual(server, obj, text);
	json_object_put(obj);
}

void robot_ipc_broadcast_windows(struct robot_server *server) {
	struct json_object *obj = json_object_new_object();
	json_object_object_add(obj, "event", json_object_new_string("windows_changed"));
	json_object_object_add(obj, "windows", build_windows_array(server));
	broadcast_dual(server, obj, NULL);
	json_object_put(obj);
}

/* --- Command Helpers --- */

static bool parse_dpms_mode(const char *s, enum robot_dpms_mode *out) {
	if (!s) return false;
	if (strcmp(s, "on") == 0)   { *out = ROBOT_DPMS_ON;   return true; }
	if (strcmp(s, "off") == 0)  { *out = ROBOT_DPMS_OFF;  return true; }
	if (strcmp(s, "doze") == 0) { *out = ROBOT_DPMS_DOZE; return true; }
	return false;
}

static bool parse_fold_mode(const char *s, enum robot_fold_mode *out) {
	if (!s) return false;
	if (strcmp(s, "auto") == 0)  { *out = ROBOT_FOLD_MODE_AUTO;  return true; }
	if (strcmp(s, "outer") == 0) { *out = ROBOT_FOLD_MODE_OUTER; return true; }
	if (strcmp(s, "inner") == 0) { *out = ROBOT_FOLD_MODE_INNER; return true; }
	return false;
}

static bool parse_power_key_mode(const char *s, enum robot_power_key_mode *out) {
	if (!s) return false;
	if (strcmp(s, "bridge") == 0) { *out = ROBOT_POWER_KEY_BRIDGE; return true; }
	if (strcmp(s, "local") == 0)  { *out = ROBOT_POWER_KEY_LOCAL;  return true; }
	return false;
}

static bool parse_display_control_mode(const char *s, enum robot_display_control_mode *out) {
	if (!s) return false;
	if (strcmp(s, "android") == 0) { *out = ROBOT_DISPLAY_CTRL_ANDROID; return true; }
	if (strcmp(s, "local") == 0)   { *out = ROBOT_DISPLAY_CTRL_LOCAL;   return true; }
	return false;
}

static struct robot_output *resolve_json_display(struct robot_server *server,
		struct json_object *req) {
	struct json_object *d_obj = NULL;
	if (!json_object_object_get_ex(req, "display", &d_obj) || !d_obj) {
		return NULL;
	}
	if (json_object_is_type(d_obj, json_type_int)) {
		return robot_output_resolve_selector(server, NULL, json_object_get_int(d_obj));
	}
	if (json_object_is_type(d_obj, json_type_string)) {
		return robot_output_resolve_selector(server, json_object_get_string(d_obj), -1);
	}
	return NULL;
}

static pid_t spawn_ipc_command(struct robot_server *server, struct json_object *req) {
	struct json_object *argv_obj = NULL;
	if (json_object_object_get_ex(req, "argv", &argv_obj) &&
			json_object_is_type(argv_obj, json_type_array)) {
		size_t n = json_object_array_length(argv_obj);
		if (n == 0 || n > 128) return -1;
		char **argv = calloc(n + 1, sizeof(char *));
		if (!argv) return -1;
		for (size_t i = 0; i < n; i++) {
			argv[i] = (char *)json_object_get_string(json_object_array_get_idx(argv_obj, i));
		}
		pid_t pid = fork();
		if (pid == 0) {
			setsid();
			if (server->wayland_display_name) {
				setenv("WAYLAND_DISPLAY", server->wayland_display_name, 1);
			}
			setenv("ROBOT_WM_SOCKET", server->ipc_socket_path, 1);
			setenv("XDG_SESSION_TYPE", "wayland", 1);
			execvp(argv[0], argv);
			_exit(127);
		}
		free(argv);
		return pid;
	}

	struct json_object *cmd_obj = NULL;
	const char *cmdline = NULL;
	if (json_object_object_get_ex(req, "command", &cmd_obj) ||
			json_object_object_get_ex(req, "exec", &cmd_obj)) {
		cmdline = json_object_get_string(cmd_obj);
	}
	if (!cmdline || !cmdline[0]) return -1;

	pid_t pid = fork();
	if (pid == 0) {
		setsid();
		if (server->wayland_display_name) {
			setenv("WAYLAND_DISPLAY", server->wayland_display_name, 1);
		}
		setenv("ROBOT_WM_SOCKET", server->ipc_socket_path, 1);
		setenv("XDG_SESSION_TYPE", "wayland", 1);
		execl("/bin/sh", "/bin/sh", "-c", cmdline, (char *)NULL);
		_exit(127);
	}
	return pid;
}

static void push_initial_snapshot(struct robot_ipc_client *client) {
	struct robot_server *server = client->server;
	if (client->fmt == ROBOT_IPC_FMT_TEXT) {
		char line[256];
		format_fold_state_text(server, line, sizeof(line));
		if (!send_line_to_client(client, line)) {
			destroy_ipc_client(client);
			return;
		}
		snprintf(line, sizeof(line), "DPMS %s init",
			robot_dpms_mode_to_str(server->dpms_mode));
		if (!send_line_to_client(client, line)) {
			destroy_ipc_client(client);
		}
	} else {
		struct json_object *fobj = build_fold_object(server, true);
		const char *fs = json_object_to_json_string_ext(fobj, JSON_C_TO_STRING_PLAIN);
		bool ok = (fs != NULL) && send_line_to_client(client, fs);
		json_object_put(fobj);
		if (!ok) {
			destroy_ipc_client(client);
			return;
		}
		const char *mstr = robot_dpms_mode_to_str(server->dpms_mode);
		struct json_object *dobj = json_object_new_object();
		json_object_object_add(dobj, "event", json_object_new_string("dpms_changed"));
		json_object_object_add(dobj, "mode", json_object_new_string(mstr));
		json_object_object_add(dobj, "on",
			json_object_new_boolean(server->dpms_mode != ROBOT_DPMS_OFF));
		json_object_object_add(dobj, "reason", json_object_new_string("init"));
		const char *ds = json_object_to_json_string_ext(dobj, JSON_C_TO_STRING_PLAIN);
		ok = (ds != NULL) && send_line_to_client(client, ds);
		json_object_put(dobj);
		if (!ok) {
			destroy_ipc_client(client);
			return;
		}
		if (server->active_output) {
			struct json_object *pobj = build_display_power_obj(
				server, server->active_output, server->active_output->power_mode, "init");
			send_json_obj(client, pobj);
			json_object_put(pobj);
		}
	}
}

/* --- Plain-Text Command Handler --- */

static void handle_text_line(struct robot_ipc_client *client, const char *line) {
	struct robot_server *server = client->server;
	client->fmt = ROBOT_IPC_FMT_TEXT;

	char cmd[64] = {0}, arg1[64] = {0}, arg2[64] = {0};
	int ntok = sscanf(line, "%63s %63s %63s", cmd, arg1, arg2);
	if (ntok < 1) {
		return;
	}

	char reply[256];
	if (strcmp(cmd, "ping") == 0) {
		snprintf(reply, sizeof(reply), "PONG");
	} else if (strcmp(cmd, "get_fold_state") == 0) {
		format_fold_state_text(server, reply, sizeof(reply));
	} else if (strcmp(cmd, "dpms") == 0) {
		enum robot_dpms_mode mode;
		if (ntok >= 2 && parse_dpms_mode(arg1, &mode) &&
				robot_output_set_dpms_mode(server, mode, "ipc")) {
			snprintf(reply, sizeof(reply), "OK dpms %s", robot_dpms_mode_to_str(mode));
		} else {
			snprintf(reply, sizeof(reply), "ERR usage: dpms on|off|doze");
		}
	} else if (strcmp(cmd, "display_control") == 0) {
		enum robot_display_control_mode mode;
		if (ntok >= 2 && parse_display_control_mode(arg1, &mode)) {
			robot_output_set_display_control(server, mode, client, "ipc");
			snprintf(reply, sizeof(reply), "OK display_control %s",
				robot_display_control_to_str(mode));
		} else {
			snprintf(reply, sizeof(reply), "ERR usage: display_control android|local");
		}
	} else if (strcmp(cmd, "display_power") == 0) {
		enum robot_dpms_mode mode;
		struct robot_output *out = (ntok >= 3)
			? robot_output_resolve_selector(server, arg1, -1) : NULL;
		if (out && parse_dpms_mode(arg2, &mode) &&
				robot_output_set_display_power(server, out, mode, "ipc")) {
			snprintf(reply, sizeof(reply), "OK display_power %d %s",
				out->display_id, robot_dpms_mode_to_str(mode));
		} else {
			snprintf(reply, sizeof(reply),
				"ERR usage: display_power <0|1|inner|outer|DSI-2|DSI-1> <on|doze|off>");
		}
	} else if (strcmp(cmd, "display_brightness") == 0) {
		struct robot_output *out = (ntok >= 3)
			? robot_output_resolve_selector(server, arg1, -1) : NULL;
		int raw = 0, max_b = 0;
		bool deferred = false;
		if (out && robot_output_set_display_brightness(
				server, out, strtod(arg2, NULL), -1, &raw, &max_b, &deferred)) {
			snprintf(reply, sizeof(reply), "OK display_brightness %d %d",
				out->display_id, raw);
		} else {
			snprintf(reply, sizeof(reply),
				"ERR usage: display_brightness <0|1|inner|outer|DSI-2|DSI-1> <0.0..1.0>");
		}
	} else if (strcmp(cmd, "fold_override") == 0) {
		enum robot_fold_mode mode;
		if (ntok >= 2 && parse_fold_mode(arg1, &mode)) {
			robot_fold_set_override(server, mode);
			snprintf(reply, sizeof(reply), "OK fold_override %s", robot_fold_mode_to_str(mode));
		} else {
			snprintf(reply, sizeof(reply), "ERR usage: fold_override auto|outer|inner");
		}
	} else if (strcmp(cmd, "power_key_mode") == 0) {
		enum robot_power_key_mode mode;
		if (ntok >= 2 && parse_power_key_mode(arg1, &mode)) {
			server->power_key_mode = mode;
			snprintf(reply, sizeof(reply), "OK power_key_mode %s",
				robot_power_key_mode_to_str(mode));
		} else {
			snprintf(reply, sizeof(reply), "ERR usage: power_key_mode bridge|local");
		}
	} else if (strcmp(cmd, "idle_timeout") == 0 && ntok >= 2) {
		int sec = atoi(arg1);
		robot_input_set_idle_timeout(server, sec);
		snprintf(reply, sizeof(reply), "OK idle_timeout %d", server->idle_timeout_s);
	} else if (strcmp(cmd, "focus_android") == 0) {
		bool ok = robot_wm_focus_android(server);
		snprintf(reply, sizeof(reply), "%s focus_android", ok ? "OK" : "ERR");
	} else if (strcmp(cmd, "fold_reveal") == 0) {
		robot_output_reveal_backlight_now(server, "ipc");
		snprintf(reply, sizeof(reply), "OK fold_reveal");
	} else if (strcmp(cmd, "subscribe") == 0) {
		if (ntok >= 2 && strcmp(arg1, "json") == 0) {
			client->fmt = ROBOT_IPC_FMT_JSON;
			snprintf(reply, sizeof(reply), "OK subscribe json");
		} else {
			client->fmt = ROBOT_IPC_FMT_TEXT;
			snprintf(reply, sizeof(reply), "OK subscribe text");
		}
		if (!send_line_to_client(client, reply)) {
			destroy_ipc_client(client);
			return;
		}
		push_initial_snapshot(client);
		return;
	} else {
		snprintf(reply, sizeof(reply), "ERR unknown command");
	}

	if (!send_line_to_client(client, reply)) {
		destroy_ipc_client(client);
	}
}

/* --- NDJSON Command Handler --- */

static void handle_json_line(struct robot_ipc_client *client, const char *line) {
	struct robot_server *server = client->server;
	client->fmt = ROBOT_IPC_FMT_JSON;

	struct json_object *req = json_tokener_parse(line);
	struct json_object *resp = json_object_new_object();

	if (!req || !json_object_is_type(req, json_type_object)) {
		json_object_object_add(resp, "ok", json_object_new_boolean(false));
		json_object_object_add(resp, "error", json_object_new_string("invalid JSON object"));
		send_json_obj(client, resp);
		json_object_put(resp);
		if (req) json_object_put(req);
		return;
	}

	struct json_object *req_id = NULL;
	if (json_object_object_get_ex(req, "req_id", &req_id) && req_id) {
		json_object_object_add(resp, "req_id", json_object_get(req_id));
	}

	struct json_object *cmd_obj = NULL;
	const char *cmd = NULL;
	if (json_object_object_get_ex(req, "cmd", &cmd_obj) &&
			json_object_is_type(cmd_obj, json_type_string)) {
		cmd = json_object_get_string(cmd_obj);
	}
	if (!cmd) {
		json_object_object_add(resp, "ok", json_object_new_boolean(false));
		json_object_object_add(resp, "error", json_object_new_string("missing 'cmd'"));
		send_json_obj(client, resp);
		json_object_put(resp);
		json_object_put(req);
		return;
	}

	json_object_object_add(resp, "cmd", json_object_new_string(cmd));
	bool send_snapshot = false;

	if (strcmp(cmd, "ping") == 0) {
		json_object_object_add(resp, "ok", json_object_new_boolean(true));
		json_object_object_add(resp, "pong", json_object_new_boolean(true));

	} else if (strcmp(cmd, "get_state") == 0) {
		json_object_object_add(resp, "ok", json_object_new_boolean(true));
		json_object_object_add(resp, "wayland_display", json_object_new_string(
			server->wayland_display_name ? server->wayland_display_name : ""));
		json_object_object_add(resp, "dpms_mode",
			json_object_new_string(robot_dpms_mode_to_str(server->dpms_mode)));
		json_object_object_add(resp, "dpms_on",
			json_object_new_boolean(server->dpms_mode != ROBOT_DPMS_OFF));
		json_object_object_add(resp, "power_key_mode",
			json_object_new_string(robot_power_key_mode_to_str(server->power_key_mode)));
		json_object_object_add(resp, "display_control",
			json_object_new_string(robot_display_control_to_str(server->display_control)));
		json_object_object_add(resp, "inner_power",
			json_object_new_string(panel_power_str(server, 0)));
		json_object_object_add(resp, "outer_power",
			json_object_new_string(panel_power_str(server, 1)));
		json_object_object_add(resp, "idle_timeout_s",
			json_object_new_int(server->idle_timeout_s));
		json_object_object_add(resp, "idle_inhibited",
			json_object_new_boolean(robot_input_is_idle_inhibited(server)));
		json_object_object_add(resp, "fold", build_fold_object(server, false));
		json_object_object_add(resp, "windows", build_windows_array(server));
		json_object_object_add(resp, "outputs", build_outputs_array(server));

	} else if (strcmp(cmd, "get_fold_state") == 0) {
		struct json_object *fobj = build_fold_object(server, false);
		json_object_object_add(fobj, "ok", json_object_new_boolean(true));
		json_object_object_add(fobj, "cmd", json_object_new_string(cmd));
		if (req_id) json_object_object_add(fobj, "req_id", json_object_get(req_id));
		send_json_obj(client, fobj);
		json_object_put(fobj);
		json_object_put(resp);
		json_object_put(req);
		return;

	} else if (strcmp(cmd, "dpms") == 0 || strcmp(cmd, "set_dpms") == 0) {
		struct json_object *m_obj = NULL, *on_obj = NULL;
		enum robot_dpms_mode mode = ROBOT_DPMS_ON;
		bool valid = false;
		if (json_object_object_get_ex(req, "mode", &m_obj) && m_obj) {
			valid = parse_dpms_mode(json_object_get_string(m_obj), &mode);
		} else if (json_object_object_get_ex(req, "on", &on_obj)) {
			mode = json_object_get_boolean(on_obj) ? ROBOT_DPMS_ON : ROBOT_DPMS_OFF;
			valid = true;
		}
		if (!valid) {
			json_object_object_add(resp, "ok", json_object_new_boolean(false));
			json_object_object_add(resp, "error",
				json_object_new_string("mode must be 'on', 'off', or 'doze'"));
		} else {
			bool ok = robot_output_set_dpms_mode(server, mode, "ipc");
			json_object_object_add(resp, "ok", json_object_new_boolean(ok));
			json_object_object_add(resp, "mode",
				json_object_new_string(robot_dpms_mode_to_str(server->dpms_mode)));
		}

	} else if (strcmp(cmd, "set_display_control") == 0 || strcmp(cmd, "display_control") == 0) {
		struct json_object *m_obj = NULL;
		enum robot_display_control_mode mode;
		if (json_object_object_get_ex(req, "mode", &m_obj) &&
				parse_display_control_mode(json_object_get_string(m_obj), &mode)) {
			robot_output_set_display_control(server, mode, client, "ipc");
			json_object_object_add(resp, "ok", json_object_new_boolean(true));
			json_object_object_add(resp, "mode",
				json_object_new_string(robot_display_control_to_str(mode)));
		} else {
			json_object_object_add(resp, "ok", json_object_new_boolean(false));
			json_object_object_add(resp, "error",
				json_object_new_string("mode must be 'android' or 'local'"));
		}

	} else if (strcmp(cmd, "display_power") == 0) {
		struct robot_output *out = resolve_json_display(server, req);
		struct json_object *m_obj = NULL;
		enum robot_dpms_mode mode;
		if (!out) {
			json_object_object_add(resp, "ok", json_object_new_boolean(false));
			json_object_object_add(resp, "error",
				json_object_new_string("unknown 'display' (use 0|1|inner|outer|DSI-2|DSI-1)"));
		} else if (!json_object_object_get_ex(req, "mode", &m_obj) ||
				!parse_dpms_mode(json_object_get_string(m_obj), &mode)) {
			json_object_object_add(resp, "ok", json_object_new_boolean(false));
			json_object_object_add(resp, "error",
				json_object_new_string("mode must be 'on', 'off', or 'doze'"));
		} else {
			bool ok = robot_output_set_display_power(server, out, mode, "ipc");
			json_object_object_add(resp, "ok", json_object_new_boolean(ok));
			json_object_object_add(resp, "id", json_object_new_int(out->display_id));
			json_object_object_add(resp, "display",
				json_object_new_string(robot_output_alias(out)));
			json_object_object_add(resp, "output",
				json_object_new_string(out->wlr_output->name ? out->wlr_output->name : ""));
			json_object_object_add(resp, "mode",
				json_object_new_string(robot_dpms_mode_to_str(out->power_mode)));
			json_object_object_add(resp, "inner",
				json_object_new_string(panel_power_str(server, 0)));
			json_object_object_add(resp, "outer",
				json_object_new_string(panel_power_str(server, 1)));
		}

	} else if (strcmp(cmd, "display_brightness") == 0) {
		struct robot_output *out = resolve_json_display(server, req);
		struct json_object *b_obj = NULL, *r_obj = NULL;
		if (!out) {
			json_object_object_add(resp, "ok", json_object_new_boolean(false));
			json_object_object_add(resp, "error",
				json_object_new_string("unknown 'display' (use 0|1|inner|outer|DSI-2|DSI-1)"));
		} else if (!json_object_object_get_ex(req, "brightness", &b_obj) &&
				!json_object_object_get_ex(req, "raw", &r_obj)) {
			json_object_object_add(resp, "ok", json_object_new_boolean(false));
			json_object_object_add(resp, "error",
				json_object_new_string("missing 'brightness' or 'raw'"));
		} else {
			double norm = b_obj ? json_object_get_double(b_obj) : 0.0;
			int raw_ov = r_obj ? json_object_get_int(r_obj) : -1;
			int raw = 0, max_b = 0;
			bool deferred = false;
			bool ok = robot_output_set_display_brightness(
				server, out, norm, raw_ov, &raw, &max_b, &deferred);
			json_object_object_add(resp, "ok", json_object_new_boolean(ok));
			json_object_object_add(resp, "id", json_object_new_int(out->display_id));
			json_object_object_add(resp, "display",
				json_object_new_string(robot_output_alias(out)));
			json_object_object_add(resp, "raw", json_object_new_int(raw));
			json_object_object_add(resp, "max", json_object_new_int(max_b));
			json_object_object_add(resp, "deferred", json_object_new_boolean(deferred));
		}

	} else if (strcmp(cmd, "set_fold_override") == 0) {
		struct json_object *m_obj = NULL;
		enum robot_fold_mode mode;
		if (json_object_object_get_ex(req, "mode", &m_obj) &&
				parse_fold_mode(json_object_get_string(m_obj), &mode)) {
			robot_fold_set_override(server, mode);
			json_object_object_add(resp, "ok", json_object_new_boolean(true));
		} else {
			json_object_object_add(resp, "ok", json_object_new_boolean(false));
			json_object_object_add(resp, "error",
				json_object_new_string("mode must be 'auto', 'outer', or 'inner'"));
		}

	} else if (strcmp(cmd, "set_power_key_mode") == 0) {
		struct json_object *m_obj = NULL;
		enum robot_power_key_mode mode;
		if (json_object_object_get_ex(req, "mode", &m_obj) &&
				parse_power_key_mode(json_object_get_string(m_obj), &mode)) {
			server->power_key_mode = mode;
			json_object_object_add(resp, "ok", json_object_new_boolean(true));
			json_object_object_add(resp, "mode",
				json_object_new_string(robot_power_key_mode_to_str(mode)));
		} else {
			json_object_object_add(resp, "ok", json_object_new_boolean(false));
			json_object_object_add(resp, "error",
				json_object_new_string("mode must be 'bridge' or 'local'"));
		}

	} else if (strcmp(cmd, "set_idle_timeout") == 0) {
		struct json_object *sec_obj = NULL;
		if (!json_object_object_get_ex(req, "seconds", &sec_obj)) {
			json_object_object_add(resp, "ok", json_object_new_boolean(false));
			json_object_object_add(resp, "error", json_object_new_string("missing 'seconds'"));
		} else {
			robot_input_set_idle_timeout(server, json_object_get_int(sec_obj));
			json_object_object_add(resp, "ok", json_object_new_boolean(true));
		}

	} else if (strcmp(cmd, "focus_window") == 0) {
		struct json_object *id_obj = NULL;
		uint64_t wid = 0;
		if (json_object_object_get_ex(req, "id", &id_obj)) {
			wid = (uint64_t)json_object_get_int64(id_obj);
		}
		struct robot_window *win = robot_window_find_by_id(server, wid);
		bool ok = win && robot_window_focus(server, win);
		json_object_object_add(resp, "ok", json_object_new_boolean(ok));
		if (!ok) json_object_object_add(resp, "error", json_object_new_string("window not found"));

	} else if (strcmp(cmd, "close_window") == 0) {
		struct json_object *id_obj = NULL;
		uint64_t wid = 0;
		if (json_object_object_get_ex(req, "id", &id_obj)) {
			wid = (uint64_t)json_object_get_int64(id_obj);
		}
		struct robot_window *win = robot_window_find_by_id(server, wid);
		bool ok = win && robot_window_close(server, win);
		json_object_object_add(resp, "ok", json_object_new_boolean(ok));
		if (!ok) json_object_object_add(resp, "error", json_object_new_string("window not found"));

	} else if (strcmp(cmd, "focus_android") == 0) {
		bool ok = robot_wm_focus_android(server);
		json_object_object_add(resp, "ok", json_object_new_boolean(ok));

	} else if (strcmp(cmd, "fold_reveal") == 0) {
		robot_output_reveal_backlight_now(server, "ipc");
		json_object_object_add(resp, "ok", json_object_new_boolean(true));

	} else if (strcmp(cmd, "launch_command") == 0) {
		pid_t pid = spawn_ipc_command(server, req);
		if (pid > 0) {
			json_object_object_add(resp, "ok", json_object_new_boolean(true));
			json_object_object_add(resp, "pid", json_object_new_int((int)pid));
		} else {
			json_object_object_add(resp, "ok", json_object_new_boolean(false));
			json_object_object_add(resp, "error",
				json_object_new_string("missing 'command'/'argv' or fork failed"));
		}

	} else if (strcmp(cmd, "send_key") == 0) {
		struct json_object *kc_obj = NULL, *pr_obj = NULL, *mod_obj = NULL;
		if (!json_object_object_get_ex(req, "keycode", &kc_obj)) {
			json_object_object_add(resp, "ok", json_object_new_boolean(false));
			json_object_object_add(resp, "error", json_object_new_string("missing 'keycode'"));
		} else {
			uint32_t keycode = (uint32_t)json_object_get_int(kc_obj);
			int pressed_state = -1;
			if (json_object_object_get_ex(req, "pressed", &pr_obj)) {
				pressed_state = json_object_get_boolean(pr_obj) ? 1 : 0;
			}
			uint32_t mods = 0;
			if (json_object_object_get_ex(req, "modifiers", &mod_obj)) {
				mods = (uint32_t)json_object_get_int64(mod_obj);
			}
			bool ok = robot_input_send_key(server, keycode, pressed_state, mods);
			json_object_object_add(resp, "ok", json_object_new_boolean(ok));
		}

	} else if (strcmp(cmd, "subscribe") == 0) {
		struct json_object *fmt_obj = NULL;
		const char *fmt = "json";
		if (json_object_object_get_ex(req, "format", &fmt_obj) && fmt_obj) {
			const char *s = json_object_get_string(fmt_obj);
			if (s && strcmp(s, "text") == 0) {
				client->fmt = ROBOT_IPC_FMT_TEXT;
				fmt = "text";
			} else {
				client->fmt = ROBOT_IPC_FMT_JSON;
				fmt = "json";
			}
		}
		json_object_object_add(resp, "ok", json_object_new_boolean(true));
		json_object_object_add(resp, "format", json_object_new_string(fmt));
		send_snapshot = true;

	} else if (strcmp(cmd, "set_debug_touch") == 0) {
		struct json_object *en_obj = NULL;
		if (!json_object_object_get_ex(req, "enabled", &en_obj)) {
			json_object_object_add(resp, "ok", json_object_new_boolean(false));
			json_object_object_add(resp, "error", json_object_new_string("missing 'enabled'"));
		} else {
			server->debug_touch = json_object_get_boolean(en_obj);
			json_object_object_add(resp, "ok", json_object_new_boolean(true));
		}

	} else {
		json_object_object_add(resp, "ok", json_object_new_boolean(false));
		json_object_object_add(resp, "error", json_object_new_string("unknown command"));
	}

	const char *resp_str = json_object_to_json_string_ext(resp, JSON_C_TO_STRING_PLAIN);
	bool sent_ok = (resp_str != NULL) && send_line_to_client(client, resp_str);
	json_object_put(resp);
	json_object_put(req);

	if (!sent_ok) {
		destroy_ipc_client(client);
		return;
	}
	if (send_snapshot) {
		push_initial_snapshot(client);
	}
}

static void handle_ipc_line(struct robot_ipc_client *client, const char *line) {
	while (*line && isspace((unsigned char)*line)) {
		line++;
	}
	if (!*line) {
		return;
	}
	if (*line == '{') {
		handle_json_line(client, line);
	} else {
		handle_text_line(client, line);
	}
}

static int handle_ipc_client_readable(int fd, uint32_t mask, void *data) {
	struct robot_ipc_client *client = data;
	if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
		destroy_ipc_client(client);
		return 0;
	}

	size_t avail = sizeof(client->read_buf) - 1 - client->read_len;
	if (avail == 0) {
		destroy_ipc_client(client);
		return 0;
	}

	ssize_t n = recv(fd, client->read_buf + client->read_len, avail, 0);
	if (n <= 0) {
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
			return 0;
		}
		destroy_ipc_client(client);
		return 0;
	}

	client->read_len += (size_t)n;
	client->read_buf[client->read_len] = '\0';

	char *start = client->read_buf;
	char *nl = NULL;
	while ((nl = strchr(start, '\n')) != NULL) {
		*nl = '\0';
		if (nl > start && *(nl - 1) == '\r') {
			*(nl - 1) = '\0';
		}
		if (*start != '\0') {
			struct robot_server *server = client->server;
			int check_fd = client->fd;
			handle_ipc_line(client, start);
			bool alive = false;
			struct robot_ipc_client *it;
			wl_list_for_each(it, &server->ipc_clients, link) {
				if (it == client && it->fd == check_fd) {
					alive = true;
					break;
				}
			}
			if (!alive) {
				return 0;
			}
		}
		start = nl + 1;
	}

	size_t remaining = (size_t)(client->read_buf + client->read_len - start);
	if (remaining > 0 && start != client->read_buf) {
		memmove(client->read_buf, start, remaining);
	}
	client->read_len = remaining;
	client->read_buf[client->read_len] = '\0';
	return 0;
}

static int handle_ipc_accept(int fd, uint32_t mask, void *data) {
	struct robot_server *server = data;
	(void)mask;

	for (;;) {
		int cfd = accept4(fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
		if (cfd < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK) break;
			if (errno == EINTR) continue;
			wlr_log(WLR_ERROR, "IPC accept error: %s", strerror(errno));
			break;
		}

		struct robot_ipc_client *client = calloc(1, sizeof(*client));
		if (!client) {
			close(cfd);
			continue;
		}
		client->server = server;
		client->fd = cfd;
		client->fmt = ROBOT_IPC_FMT_JSON;
		client->read_source = wl_event_loop_add_fd(
			server->event_loop, cfd, WL_EVENT_READABLE,
			handle_ipc_client_readable, client);
		wl_list_insert(&server->ipc_clients, &client->link);
	}
	return 0;
}

bool robot_ipc_init(struct robot_server *server) {
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		wlr_log(WLR_ERROR, "IPC socket() failed: %s", strerror(errno));
		return false;
	}

	struct sockaddr_un addr = {0};
	addr.sun_family = AF_UNIX;
	size_t path_len = strlen(server->ipc_socket_path);
	if (path_len >= sizeof(addr.sun_path)) {
		wlr_log(WLR_ERROR, "IPC socket path too long: %s", server->ipc_socket_path);
		close(fd);
		return false;
	}
	memcpy(addr.sun_path, server->ipc_socket_path, path_len + 1);

	unlink(server->ipc_socket_path);
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		wlr_log(WLR_ERROR, "IPC bind(%s) failed: %s",
			server->ipc_socket_path, strerror(errno));
		close(fd);
		return false;
	}
	chmod(server->ipc_socket_path, 0600);
	struct stat sock_st = {0};
	if (stat(server->ipc_socket_path, &sock_st) == 0) {
		server->ipc_sock_dev = (uint64_t)sock_st.st_dev;
		server->ipc_sock_ino = (uint64_t)sock_st.st_ino;
	}

	if (listen(fd, 16) < 0) {
		wlr_log(WLR_ERROR, "IPC listen() failed: %s", strerror(errno));
		close(fd);
		unlink(server->ipc_socket_path);
		return false;
	}

	server->ipc_fd = fd;
	server->ipc_accept_source = wl_event_loop_add_fd(
		server->event_loop, fd, WL_EVENT_READABLE, handle_ipc_accept, server);

	wlr_log(WLR_INFO, "Control socket listening on %s", server->ipc_socket_path);
	return true;
}

void robot_ipc_finish(struct robot_server *server) {
	struct robot_ipc_client *client, *tmp;
	wl_list_for_each_safe(client, tmp, &server->ipc_clients, link) {
		destroy_ipc_client(client);
	}
	if (server->ipc_accept_source) {
		wl_event_source_remove(server->ipc_accept_source);
		server->ipc_accept_source = NULL;
	}
	if (server->ipc_fd >= 0) {
		close(server->ipc_fd);
		server->ipc_fd = -1;
		struct stat sock_st = {0};
		if (server->ipc_sock_ino == 0 ||
				(stat(server->ipc_socket_path, &sock_st) == 0 &&
				 (uint64_t)sock_st.st_dev == server->ipc_sock_dev &&
				 (uint64_t)sock_st.st_ino == server->ipc_sock_ino)) {
			unlink(server->ipc_socket_path);
		}
	}
}
