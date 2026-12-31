#include "lwc.h"

#include <errno.h>
#include <fcntl.h>
#include <json.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

/* ============================================================================
 * Helpers: Directory creation, Peer Auth, FD FIFO, Framed Send
 * ============================================================================ */

static void ensure_parent_dir(const char *path) {
	char tmp[256];
	snprintf(tmp, sizeof(tmp), "%s", path);
	char *slash = strrchr(tmp, '/');
	if (!slash || slash == tmp) {
		return;
	}
	*slash = '\0';
	mkdir(tmp, 0770);
}

static bool peer_uid_allowed(uid_t uid) {
	return uid == LINUX_WM_ALLOWED_UID_ROOT ||
		uid == LINUX_WM_ALLOWED_UID_SYSTEM ||
		uid == getuid();
}

static void close_fd_array(int *fds, size_t count) {
	for (size_t i = 0; i < count; i++) {
		if (fds[i] >= 0) {
			close(fds[i]);
			fds[i] = -1;
		}
	}
}

static void ipc_disconnect_client(struct lwc_server *server) {
	struct lwc_ipc_client *c = server->ipc_client;
	if (!c) {
		return;
	}
	server->ipc_client = NULL;

	if (c->read_source) {
		wl_event_source_remove(c->read_source);
		c->read_source = NULL;
	}
	if (c->fd >= 0) {
		close(c->fd);
		c->fd = -1;
	}
	close_fd_array(c->rx_fds, c->rx_fd_count);
	c->rx_fd_count = 0;
	free(c->rx_buf);
	free(c);

	if (!server->shutting_down) {
		wlr_log(WLR_INFO, "Android IPC client disconnected; tearing down swapchains");
		lwc_window_teardown_all_swapchains(server);
	}
}

static bool ipc_send_json_with_fds(struct lwc_server *server, struct json_object *obj,
		const int *fds, size_t fd_count) {
	struct lwc_ipc_client *c = server->ipc_client;
	if (!c || c->fd < 0 || !obj) {
		return false;
	}
	if (fd_count > LINUX_WM_MAX_FDS) {
		return false;
	}

	json_object_object_add(obj, "fd_count", json_object_new_int((int)fd_count));

	size_t json_len = 0;
	const char *json_str = json_object_to_json_string_length(
		obj, JSON_C_TO_STRING_PLAIN, &json_len);
	if (!json_str || json_len == 0 || json_len > LINUX_WM_MAX_PAYLOAD) {
		wlr_log(WLR_ERROR, "IPC message exceeds max payload (%zu bytes)", json_len);
		return false;
	}

	uint8_t hdr[LINUX_WM_FRAME_HEADER_SIZE];
	linux_wm_put_le32(hdr, (uint32_t)json_len);

	size_t total = sizeof(hdr) + json_len;
	size_t sent = 0;
	bool sent_fds = (fd_count == 0);

	while (sent < total) {
		struct iovec iov[2];
		size_t iov_cnt = 0;
		if (sent < sizeof(hdr)) {
			iov[iov_cnt].iov_base = hdr + sent;
			iov[iov_cnt].iov_len = sizeof(hdr) - sent;
			iov_cnt++;
			iov[iov_cnt].iov_base = (void *)json_str;
			iov[iov_cnt].iov_len = json_len;
			iov_cnt++;
		} else {
			size_t off = sent - sizeof(hdr);
			iov[iov_cnt].iov_base = (void *)(json_str + off);
			iov[iov_cnt].iov_len = json_len - off;
			iov_cnt++;
		}

		struct msghdr msg;
		memset(&msg, 0, sizeof(msg));
		msg.msg_iov = iov;
		msg.msg_iovlen = iov_cnt;

		union {
			char buf[CMSG_SPACE(sizeof(int) * LINUX_WM_MAX_FDS)];
			struct cmsghdr align;
		} ctrl;

		if (!sent_fds) {
			memset(&ctrl, 0, sizeof(ctrl));
			msg.msg_control = ctrl.buf;
			msg.msg_controllen = CMSG_SPACE(sizeof(int) * fd_count);
			struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
			cmsg->cmsg_level = SOL_SOCKET;
			cmsg->cmsg_type = SCM_RIGHTS;
			cmsg->cmsg_len = CMSG_LEN(sizeof(int) * fd_count);
			memcpy(CMSG_DATA(cmsg), fds, sizeof(int) * fd_count);
		}

		ssize_t n = sendmsg(c->fd, &msg, MSG_NOSIGNAL);
		if (n > 0) {
			sent += (size_t)n;
			sent_fds = true;
			continue;
		}
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			struct pollfd pfd = { .fd = c->fd, .events = POLLOUT };
			int prc = poll(&pfd, 1, 250);
			if (prc > 0 && (pfd.revents & POLLOUT)) {
				continue;
			}
		}
		wlr_log(WLR_ERROR, "IPC sendmsg failed: %s", strerror(errno));
		ipc_disconnect_client(server);
		return false;
	}
	return true;
}

static bool ipc_send_json(struct lwc_server *server, struct json_object *obj) {
	return ipc_send_json_with_fds(server, obj, NULL, 0);
}

/* ============================================================================
 * Host -> Android Message Serializers
 * ============================================================================ */

void lwc_ipc_send_hello(struct lwc_server *server) {
	if (!server->ipc_client) {
		return;
	}
	struct json_object *obj = json_object_new_object();
	json_object_object_add(obj, "type", json_object_new_string(LINUX_WM_MSG_HELLO));
	json_object_object_add(obj, "protocol_version", json_object_new_int(LINUX_WM_PROTO_VERSION));
	json_object_object_add(obj, "wayland_display",
		json_object_new_string(server->wayland_display_name ? server->wayland_display_name : ""));
	json_object_object_add(obj, "x11_display",
		json_object_new_string(lwc_xwayland_display_name(server)));
	json_object_object_add(obj, "has_dmabuf", json_object_new_boolean(server->has_dmabuf));
	json_object_object_add(obj, "has_syncobj", json_object_new_boolean(server->has_syncobj));
	ipc_send_json(server, obj);
	json_object_put(obj);
}

void lwc_ipc_send_window_created(struct lwc_server *server, const struct lwc_window *win) {
	if (!server->ipc_client || !win) {
		return;
	}
	struct json_object *obj = json_object_new_object();
	json_object_object_add(obj, "type", json_object_new_string(LINUX_WM_MSG_WINDOW_CREATED));
	json_object_object_add(obj, "win_id", json_object_new_uint64(win->id));
	json_object_object_add(obj, "app_id", json_object_new_string(win->app_id ? win->app_id : ""));
	json_object_object_add(obj, "title", json_object_new_string(win->title ? win->title : ""));
	json_object_object_add(obj, "pid", json_object_new_int((int)win->pid));
	json_object_object_add(obj, "is_xwayland", json_object_new_boolean(win->is_xwayland));
	json_object_object_add(obj, "parent_win_id", json_object_new_uint64(win->parent_win_id));
	json_object_object_add(obj, "is_modal", json_object_new_boolean(win->is_modal));
	json_object_object_add(obj, "min_w", json_object_new_int(win->min_w));
	json_object_object_add(obj, "min_h", json_object_new_int(win->min_h));
	json_object_object_add(obj, "max_w", json_object_new_int(win->max_w));
	json_object_object_add(obj, "max_h", json_object_new_int(win->max_h));
	json_object_object_add(obj, "init_w", json_object_new_int(win->init_w));
	json_object_object_add(obj, "init_h", json_object_new_int(win->init_h));
	json_object_object_add(obj, "icon_png_b64",
		json_object_new_string(win->icon_png_b64 ? win->icon_png_b64 : ""));
	ipc_send_json(server, obj);
	json_object_put(obj);
}

void lwc_ipc_send_window_updated(struct lwc_server *server, const struct lwc_window *win,
		bool icon_changed) {
	if (!server->ipc_client || !win) {
		return;
	}
	struct json_object *obj = json_object_new_object();
	json_object_object_add(obj, "type", json_object_new_string(LINUX_WM_MSG_WINDOW_UPDATED));
	json_object_object_add(obj, "win_id", json_object_new_uint64(win->id));
	json_object_object_add(obj, "app_id", json_object_new_string(win->app_id ? win->app_id : ""));
	json_object_object_add(obj, "title", json_object_new_string(win->title ? win->title : ""));
	json_object_object_add(obj, "min_w", json_object_new_int(win->min_w));
	json_object_object_add(obj, "min_h", json_object_new_int(win->min_h));
	json_object_object_add(obj, "max_w", json_object_new_int(win->max_w));
	json_object_object_add(obj, "max_h", json_object_new_int(win->max_h));
	json_object_object_add(obj, "icon_changed", json_object_new_boolean(icon_changed));
	json_object_object_add(obj, "icon_png_b64",
		json_object_new_string((icon_changed && win->icon_png_b64) ? win->icon_png_b64 : ""));
	ipc_send_json(server, obj);
	json_object_put(obj);
}

void lwc_ipc_send_window_destroyed(struct lwc_server *server, uint32_t win_id) {
	if (!server->ipc_client || win_id == 0) {
		return;
	}
	struct json_object *obj = json_object_new_object();
	json_object_object_add(obj, "type", json_object_new_string(LINUX_WM_MSG_WINDOW_DESTROYED));
	json_object_object_add(obj, "win_id", json_object_new_uint64(win_id));
	ipc_send_json(server, obj);
	json_object_put(obj);
}

void lwc_ipc_send_window_activate_request(struct lwc_server *server, uint32_t win_id) {
	if (!server->ipc_client || win_id == 0) {
		return;
	}
	struct json_object *obj = json_object_new_object();
	json_object_object_add(obj, "type", json_object_new_string(LINUX_WM_MSG_WINDOW_ACTIVATE_REQ));
	json_object_object_add(obj, "win_id", json_object_new_uint64(win_id));
	ipc_send_json(server, obj);
	json_object_put(obj);
}

void lwc_ipc_send_frame_ready(struct lwc_server *server, uint32_t win_id, uint32_t popup_id,
		uint32_t generation, uint32_t slot, int width, int height, int acquire_fence_fd) {
	if (!server->ipc_client) {
		return;
	}
	bool has_fence = (acquire_fence_fd >= 0);
	struct json_object *obj = json_object_new_object();
	json_object_object_add(obj, "type", json_object_new_string(LINUX_WM_MSG_FRAME_READY));
	json_object_object_add(obj, "win_id", json_object_new_uint64(win_id));
	json_object_object_add(obj, "popup_id", json_object_new_uint64(popup_id));
	json_object_object_add(obj, "generation", json_object_new_uint64(generation));
	json_object_object_add(obj, "slot", json_object_new_uint64(slot));
	json_object_object_add(obj, "width", json_object_new_int(width));
	json_object_object_add(obj, "height", json_object_new_int(height));
	json_object_object_add(obj, "has_fence", json_object_new_boolean(has_fence));

	if (has_fence) {
		ipc_send_json_with_fds(server, obj, &acquire_fence_fd, 1);
	} else {
		ipc_send_json(server, obj);
	}
	json_object_put(obj);
}

void lwc_ipc_send_popup_created(struct lwc_server *server, const struct lwc_popup *popup) {
	if (!server->ipc_client || !popup || popup->id == 0) {
		return;
	}
	struct json_object *obj = json_object_new_object();
	json_object_object_add(obj, "type", json_object_new_string(LINUX_WM_MSG_POPUP_CREATED));
	json_object_object_add(obj, "popup_id", json_object_new_uint64(popup->id));
	json_object_object_add(obj, "parent_win_id", json_object_new_uint64(popup->parent_win_id));
	json_object_object_add(obj, "x", json_object_new_int(popup->rel_x));
	json_object_object_add(obj, "y", json_object_new_int(popup->rel_y));
	json_object_object_add(obj, "width", json_object_new_int(popup->width));
	json_object_object_add(obj, "height", json_object_new_int(popup->height));
	ipc_send_json(server, obj);
	json_object_put(obj);
}

void lwc_ipc_send_popup_repositioned(struct lwc_server *server, const struct lwc_popup *popup) {
	if (!server->ipc_client || !popup || popup->id == 0) {
		return;
	}
	struct json_object *obj = json_object_new_object();
	json_object_object_add(obj, "type", json_object_new_string(LINUX_WM_MSG_POPUP_REPOSITIONED));
	json_object_object_add(obj, "popup_id", json_object_new_uint64(popup->id));
	json_object_object_add(obj, "parent_win_id", json_object_new_uint64(popup->parent_win_id));
	json_object_object_add(obj, "x", json_object_new_int(popup->rel_x));
	json_object_object_add(obj, "y", json_object_new_int(popup->rel_y));
	json_object_object_add(obj, "width", json_object_new_int(popup->width));
	json_object_object_add(obj, "height", json_object_new_int(popup->height));
	ipc_send_json(server, obj);
	json_object_put(obj);
}

void lwc_ipc_send_popup_destroyed(struct lwc_server *server, uint32_t popup_id,
		uint32_t parent_win_id) {
	if (!server->ipc_client || popup_id == 0) {
		return;
	}
	struct json_object *obj = json_object_new_object();
	json_object_object_add(obj, "type", json_object_new_string(LINUX_WM_MSG_POPUP_DESTROYED));
	json_object_object_add(obj, "popup_id", json_object_new_uint64(popup_id));
	json_object_object_add(obj, "parent_win_id", json_object_new_uint64(parent_win_id));
	ipc_send_json(server, obj);
	json_object_put(obj);
}

void lwc_ipc_send_ime_state(struct lwc_server *server, uint32_t win_id, bool enabled,
		bool show_keyboard, uint32_t content_hint, uint32_t content_purpose,
		int cursor_x, int cursor_y, int cursor_w, int cursor_h,
		const char *surrounding_text, uint32_t surrounding_cursor, uint32_t surrounding_anchor) {
	if (!server->ipc_client) {
		return;
	}
	struct json_object *obj = json_object_new_object();
	json_object_object_add(obj, "type", json_object_new_string(LINUX_WM_MSG_IME_STATE));
	json_object_object_add(obj, "win_id", json_object_new_uint64(win_id));
	json_object_object_add(obj, "enabled", json_object_new_boolean(enabled));
	json_object_object_add(obj, "show_keyboard", json_object_new_boolean(enabled && show_keyboard));
	json_object_object_add(obj, "content_hint", json_object_new_uint64(content_hint));
	json_object_object_add(obj, "content_purpose", json_object_new_uint64(content_purpose));
	json_object_object_add(obj, "cursor_x", json_object_new_int(cursor_x));
	json_object_object_add(obj, "cursor_y", json_object_new_int(cursor_y));
	json_object_object_add(obj, "cursor_w", json_object_new_int(cursor_w));
	json_object_object_add(obj, "cursor_h", json_object_new_int(cursor_h));
	json_object_object_add(obj, "surrounding_text",
		json_object_new_string(surrounding_text ? surrounding_text : ""));
	json_object_object_add(obj, "surrounding_cursor", json_object_new_uint64(surrounding_cursor));
	json_object_object_add(obj, "surrounding_anchor", json_object_new_uint64(surrounding_anchor));
	ipc_send_json(server, obj);
	json_object_put(obj);
}

void lwc_ipc_send_clipboard_changed(struct lwc_server *server,
		const char *const *mime_types, size_t num_mimes, const char *text, uint32_t serial) {
	if (!server->ipc_client) {
		return;
	}
	struct json_object *obj = json_object_new_object();
	json_object_object_add(obj, "type", json_object_new_string(LINUX_WM_MSG_CLIPBOARD_CHANGED));
	struct json_object *mimes = json_object_new_array();
	for (size_t i = 0; i < num_mimes; i++) {
		if (mime_types[i]) {
			json_object_array_add(mimes, json_object_new_string(mime_types[i]));
		}
	}
	json_object_object_add(obj, "mime_types", mimes);
	json_object_object_add(obj, "text", json_object_new_string(text ? text : ""));
	json_object_object_add(obj, "serial", json_object_new_uint64(serial));
	ipc_send_json(server, obj);
	json_object_put(obj);
}

/* ============================================================================
 * Android -> Host Command Parsing & Dispatch
 * ============================================================================ */

static uint32_t json_get_u32(struct json_object *obj, const char *key, uint32_t def) {
	struct json_object *val = NULL;
	if (!json_object_object_get_ex(obj, key, &val) || !val) {
		return def;
	}
	return (uint32_t)json_object_get_uint64(val);
}

static int32_t json_get_i32(struct json_object *obj, const char *key, int32_t def) {
	struct json_object *val = NULL;
	if (!json_object_object_get_ex(obj, key, &val) || !val) {
		return def;
	}
	return (int32_t)json_object_get_int(val);
}

static uint64_t json_get_u64(struct json_object *obj, const char *key, uint64_t def) {
	struct json_object *val = NULL;
	if (!json_object_object_get_ex(obj, key, &val) || !val) {
		return def;
	}
	if (json_object_is_type(val, json_type_string)) {
		const char *s = json_object_get_string(val);
		return s ? strtoull(s, NULL, 0) : def;
	}
	return json_object_get_uint64(val);
}

static double json_get_double(struct json_object *obj, const char *key, double def) {
	struct json_object *val = NULL;
	if (!json_object_object_get_ex(obj, key, &val) || !val) {
		return def;
	}
	return json_object_get_double(val);
}

static bool json_get_bool(struct json_object *obj, const char *key, bool def) {
	struct json_object *val = NULL;
	if (!json_object_object_get_ex(obj, key, &val) || !val) {
		return def;
	}
	return json_object_get_boolean(val);
}

static const char *json_get_str(struct json_object *obj, const char *key, const char *def) {
	struct json_object *val = NULL;
	if (!json_object_object_get_ex(obj, key, &val) || !val) {
		return def;
	}
	const char *s = json_object_get_string(val);
	return s ? s : def;
}

static void handle_cmd_register_swapchain(struct lwc_server *server, struct json_object *obj,
		int *fds, size_t fd_count) {
	uint32_t win_id = json_get_u32(obj, "win_id", 0);
	uint32_t popup_id = json_get_u32(obj, "popup_id", 0);
	uint32_t generation = json_get_u32(obj, "generation", 0);
	int width = json_get_i32(obj, "width", 0);
	int height = json_get_i32(obj, "height", 0);
	const char *buf_type = json_get_str(obj, "buffer_type", LINUX_WM_BUF_TYPE_DMABUF);
	bool is_shm = (strcmp(buf_type, LINUX_WM_BUF_TYPE_SHM) == 0);

	struct lwc_target *target = lwc_find_target(server, win_id, popup_id);
	if (!target) {
		wlr_log(WLR_DEBUG, "register_swapchain for unknown target (win=%u popup=%u)",
			win_id, popup_id);
		return;
	}

	struct json_object *slots_arr = NULL;
	if (!json_object_object_get_ex(obj, "slots", &slots_arr) ||
			!json_object_is_type(slots_arr, json_type_array)) {
		lwc_target_register_swapchain(target, generation, 0, 0, is_shm, NULL, 0);
		return;
	}

	size_t n_slots = json_object_array_length(slots_arr);
	if (n_slots > LINUX_WM_MAX_SWAPCHAIN_SLOTS) {
		wlr_log(WLR_ERROR, "register_swapchain: too many slots (%zu)", n_slots);
		return;
	}
	if (n_slots == 0) {
		lwc_target_register_swapchain(target, generation, 0, 0, is_shm, NULL, 0);
		return;
	}

	struct lwc_slot_desc descs[LINUX_WM_MAX_SWAPCHAIN_SLOTS];
	memset(descs, 0, sizeof(descs));
	size_t fd_cursor = 0;

	for (size_t i = 0; i < n_slots; i++) {
		struct json_object *so = json_object_array_get_idx(slots_arr, i);
		if (!so || !json_object_is_type(so, json_type_object)) {
			return;
		}
		descs[i].slot_id = json_get_u32(so, "slot", (uint32_t)i);
		descs[i].drm_fourcc = json_get_u32(so, "drm_fourcc", 0);
		descs[i].modifier = json_get_u64(so, "modifier", 0);
		for (uint32_t p = 0; p < LINUX_WM_MAX_DMABUF_PLANES; p++) {
			descs[i].fd[p] = -1;
		}

		struct json_object *planes_arr = NULL;
		if (json_object_object_get_ex(so, "planes", &planes_arr) &&
				json_object_is_type(planes_arr, json_type_array) &&
				json_object_array_length(planes_arr) > 0) {
			size_t np = json_object_array_length(planes_arr);
			if (np > LINUX_WM_MAX_DMABUF_PLANES || fd_cursor + np > fd_count) {
				wlr_log(WLR_ERROR, "register_swapchain: invalid plane/fd count");
				return;
			}
			descs[i].n_planes = (uint32_t)np;
			for (size_t p = 0; p < np; p++) {
				struct json_object *po = json_object_array_get_idx(planes_arr, p);
				descs[i].stride[p] = json_get_u32(po, "stride", 0);
				descs[i].offset[p] = json_get_u32(po, "offset", 0);
				descs[i].fd[p] = fds[fd_cursor++];
			}
		} else {
			if (fd_cursor >= fd_count) {
				wlr_log(WLR_ERROR, "register_swapchain: insufficient FDs (need > %zu)", fd_count);
				return;
			}
			descs[i].n_planes = 1;
			descs[i].stride[0] = json_get_u32(so, "stride", 0);
			descs[i].offset[0] = json_get_u32(so, "offset", 0);
			descs[i].fd[0] = fds[fd_cursor++];
		}
	}

	lwc_target_register_swapchain(target, generation, width, height, is_shm,
		descs, (uint32_t)n_slots);
}

static void handle_cmd_buffer_release(struct lwc_server *server, struct json_object *obj,
		int *fds, size_t fd_count) {
	uint32_t win_id = json_get_u32(obj, "win_id", 0);
	uint32_t popup_id = json_get_u32(obj, "popup_id", 0);
	uint32_t generation = json_get_u32(obj, "generation", 0);
	uint32_t slot = json_get_u32(obj, "slot", 0);
	bool has_fence = json_get_bool(obj, "has_fence", fd_count > 0);

	int fence_fd = -1;
	if (has_fence && fd_count >= 1) {
		fence_fd = fds[0];
		fds[0] = -1; /* Ownership transferred to lwc_target_release_slot */
	}

	struct lwc_target *target = lwc_find_target(server, win_id, popup_id);
	if (!target) {
		if (fence_fd >= 0) {
			close(fence_fd);
		}
		return;
	}
	lwc_target_release_slot(target, generation, slot, fence_fd);
}

static void handle_cmd_clipboard_set(struct lwc_server *server, struct json_object *obj) {
	const char *text = json_get_str(obj, "text", "");
	const char *mimes[16];
	size_t n_mimes = 0;

	struct json_object *arr = NULL;
	if (json_object_object_get_ex(obj, "mime_types", &arr) &&
			json_object_is_type(arr, json_type_array)) {
		size_t len = json_object_array_length(arr);
		for (size_t i = 0; i < len && n_mimes < 16; i++) {
			struct json_object *el = json_object_array_get_idx(arr, i);
			const char *m = el ? json_object_get_string(el) : NULL;
			if (m && m[0]) {
				mimes[n_mimes++] = m;
			}
		}
	}
	lwc_clipboard_set_from_android(server, mimes, n_mimes, text);
}

static void dispatch_ipc_message(struct lwc_server *server, struct json_object *obj,
		int *fds, size_t fd_count) {
	const char *type = json_get_str(obj, "type", "");
	if (!type[0]) {
		return;
	}

	if (strcmp(type, LINUX_WM_MSG_CONFIGURE) == 0) {
		uint32_t win_id = json_get_u32(obj, "win_id", 0);
		struct lwc_window *win = lwc_window_find_by_id(server, win_id);
		if (win) {
			lwc_window_configure(win,
				json_get_i32(obj, "phys_w", 0),
				json_get_i32(obj, "phys_h", 0),
				json_get_double(obj, "scale", LINUX_WM_DEFAULT_SCALE),
				json_get_bool(obj, "focused", win->focused),
				json_get_bool(obj, "suspended", win->target.suspended),
				json_get_bool(obj, "freeform", win->freeform));
		}
	} else if (strcmp(type, LINUX_WM_MSG_REGISTER_SWAPCHAIN) == 0) {
		handle_cmd_register_swapchain(server, obj, fds, fd_count);
	} else if (strcmp(type, LINUX_WM_MSG_BUFFER_RELEASE) == 0) {
		handle_cmd_buffer_release(server, obj, fds, fd_count);
	} else if (strcmp(type, LINUX_WM_MSG_FOCUS_WINDOW) == 0) {
		uint32_t win_id = json_get_u32(obj, "win_id", 0);
		bool focused = json_get_bool(obj, "focused", true);
		struct lwc_window *win = lwc_window_find_by_id(server, win_id);
		lwc_window_set_focus(server, win, focused);
	} else if (strcmp(type, LINUX_WM_MSG_CLOSE_WINDOW) == 0) {
		uint32_t win_id = json_get_u32(obj, "win_id", 0);
		bool force = json_get_bool(obj, "force", false);
		struct lwc_window *win = lwc_window_find_by_id(server, win_id);
		if (win) {
			lwc_window_close(win, force);
		}
	} else if (strcmp(type, LINUX_WM_MSG_DISMISS_POPUP) == 0) {
		uint32_t popup_id = json_get_u32(obj, "popup_id", 0);
		struct lwc_popup *popup = lwc_popup_find_by_id(server, popup_id);
		if (popup) {
			lwc_popup_dismiss(popup);
		}
	} else if (strcmp(type, LINUX_WM_MSG_TOUCH_EVENT) == 0) {
		lwc_input_handle_touch(server,
			json_get_u32(obj, "win_id", 0),
			json_get_u32(obj, "popup_id", 0),
			json_get_str(obj, "action", ""),
			json_get_i32(obj, "touch_id", 0),
			json_get_double(obj, "x", 0.0),
			json_get_double(obj, "y", 0.0),
			json_get_u32(obj, "time_ms", 0));
	} else if (strcmp(type, LINUX_WM_MSG_POINTER_EVENT) == 0) {
		bool has_coords = json_object_object_get_ex(obj, "x", NULL) &&
			json_object_object_get_ex(obj, "y", NULL);
		lwc_input_handle_pointer(server,
			json_get_u32(obj, "win_id", 0),
			json_get_u32(obj, "popup_id", 0),
			json_get_str(obj, "action", ""),
			has_coords,
			json_get_double(obj, "x", 0.0),
			json_get_double(obj, "y", 0.0),
			json_get_u32(obj, "button", 0),
			json_get_bool(obj, "pressed", false),
			json_get_str(obj, "axis", LINUX_WM_AXIS_VERTICAL),
			json_get_double(obj, "axis_value", 0.0),
			json_get_i32(obj, "axis_discrete", 0),
			json_get_u32(obj, "time_ms", 0));
	} else if (strcmp(type, LINUX_WM_MSG_KEY_EVENT) == 0) {
		lwc_input_handle_key(server,
			json_get_u32(obj, "win_id", 0),
			json_get_u32(obj, "keycode", 0),
			json_get_bool(obj, "pressed", false),
			json_get_i32(obj, "mods_depressed", -1),
			json_get_u32(obj, "mods_latched", 0),
			json_get_u32(obj, "mods_locked", 0),
			json_get_u32(obj, "group", 0),
			json_get_u32(obj, "time_ms", 0));
	} else if (strcmp(type, LINUX_WM_MSG_IME_COMMIT) == 0) {
		lwc_ime_handle_commit(server,
			json_get_u32(obj, "win_id", 0),
			json_get_str(obj, "text", ""));
	} else if (strcmp(type, LINUX_WM_MSG_IME_PREEDIT) == 0) {
		lwc_ime_handle_preedit(server,
			json_get_u32(obj, "win_id", 0),
			json_get_str(obj, "text", ""),
			json_get_i32(obj, "cursor_begin", 0),
			json_get_i32(obj, "cursor_end", 0));
	} else if (strcmp(type, LINUX_WM_MSG_IME_DELETE_SURROUNDING) == 0) {
		uint32_t before_b = json_get_u32(obj, "before_bytes", 0);
		uint32_t after_b = json_get_u32(obj, "after_bytes", 0);
		uint32_t before_c = json_get_u32(obj, "before_chars", before_b);
		uint32_t after_c = json_get_u32(obj, "after_chars", after_b);
		lwc_ime_handle_delete_surrounding(server,
			json_get_u32(obj, "win_id", 0),
			before_b, after_b, before_c, after_c);
	} else if (strcmp(type, LINUX_WM_MSG_CLIPBOARD_SET) == 0) {
		handle_cmd_clipboard_set(server, obj);
	} else {
		wlr_log(WLR_DEBUG, "Ignoring unknown IPC message type '%s'", type);
	}
}

/* ============================================================================
 * Stream Reader & Socket Accept Loop
 * ============================================================================ */

static bool process_rx_frames(struct lwc_ipc_client *c) {
	struct lwc_server *server = c->server;

	while (c->rx_len >= LINUX_WM_FRAME_HEADER_SIZE) {
		uint32_t payload_len = linux_wm_get_le32(c->rx_buf);
		if (payload_len == 0 || payload_len > LINUX_WM_MAX_PAYLOAD) {
			wlr_log(WLR_ERROR, "IPC framing error: invalid payload_len=%u", payload_len);
			return false;
		}
		size_t frame_len = LINUX_WM_FRAME_HEADER_SIZE + (size_t)payload_len;
		if (c->rx_len < frame_len) {
			break;
		}

		struct json_tokener *tok = json_tokener_new();
		if (!tok) {
			return false;
		}
		struct json_object *obj = json_tokener_parse_ex(
			tok, (const char *)(c->rx_buf + LINUX_WM_FRAME_HEADER_SIZE), (int)payload_len);
		enum json_tokener_error jerr = json_tokener_get_error(tok);
		json_tokener_free(tok);

		/* Consume frame bytes before dispatching (dispatch could disconnect!) */
		size_t remaining = c->rx_len - frame_len;
		if (remaining > 0) {
			memmove(c->rx_buf, c->rx_buf + frame_len, remaining);
		}
		c->rx_len = remaining;

		if (jerr != json_tokener_success || !obj ||
				!json_object_is_type(obj, json_type_object)) {
			wlr_log(WLR_ERROR, "IPC JSON parse error: %s", json_tokener_error_desc(jerr));
			if (obj) {
				json_object_put(obj);
			}
			return false;
		}

		int32_t fd_count_i = json_get_i32(obj, "fd_count", 0);
		if (fd_count_i < 0 || (uint32_t)fd_count_i > LINUX_WM_MAX_FDS ||
				(size_t)fd_count_i > c->rx_fd_count) {
			wlr_log(WLR_ERROR,
				"IPC FD count mismatch: declared=%d queued=%zu",
				fd_count_i, c->rx_fd_count);
			json_object_put(obj);
			return false;
		}

		size_t fd_count = (size_t)fd_count_i;
		int fds[LINUX_WM_MAX_FDS];
		for (size_t i = 0; i < LINUX_WM_MAX_FDS; i++) {
			fds[i] = -1;
		}
		if (fd_count > 0) {
			memcpy(fds, c->rx_fds, sizeof(int) * fd_count);
			size_t left = c->rx_fd_count - fd_count;
			if (left > 0) {
				memmove(c->rx_fds, c->rx_fds + fd_count, sizeof(int) * left);
			}
			c->rx_fd_count = left;
		}

		dispatch_ipc_message(server, obj, fds, fd_count);
		/* Close any FDs not consumed/transferred by the handler */
		close_fd_array(fds, fd_count);
		json_object_put(obj);

		if (server->ipc_client != c) {
			/* Disconnected during dispatch */
			return true;
		}
	}
	return true;
}

static int handle_ipc_client_readable(int fd, uint32_t mask, void *data) {
	struct lwc_ipc_client *c = data;
	struct lwc_server *server = c->server;

	if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
		ipc_disconnect_client(server);
		return 0;
	}

	for (;;) {
		size_t space = c->rx_cap - c->rx_len;
		if (space == 0) {
			wlr_log(WLR_ERROR, "IPC receive buffer full without complete frame");
			ipc_disconnect_client(server);
			return 0;
		}

		struct iovec iov = {
			.iov_base = c->rx_buf + c->rx_len,
			.iov_len = space,
		};
		union {
			char buf[CMSG_SPACE(sizeof(int) * LINUX_WM_MAX_FDS * 2)];
			struct cmsghdr align;
		} ctrl;

		struct msghdr msg;
		memset(&msg, 0, sizeof(msg));
		msg.msg_iov = &iov;
		msg.msg_iovlen = 1;
		msg.msg_control = ctrl.buf;
		msg.msg_controllen = sizeof(ctrl.buf);

		ssize_t n = recvmsg(fd, &msg, MSG_CMSG_CLOEXEC);
		if (n < 0) {
			if (errno == EINTR) {
				continue;
			}
			if (errno == EAGAIN || errno == EWOULDBLOCK) {
				break;
			}
			wlr_log(WLR_ERROR, "IPC recvmsg error: %s", strerror(errno));
			ipc_disconnect_client(server);
			return 0;
		}
		if (n == 0) {
			ipc_disconnect_client(server);
			return 0;
		}

		bool fd_overflow = (msg.msg_flags & MSG_CTRUNC) != 0;
		for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm != NULL;
				cm = CMSG_NXTHDR(&msg, cm)) {
			if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
				size_t bytes = cm->cmsg_len - CMSG_LEN(0);
				size_t count = bytes / sizeof(int);
				int *in_fds = (int *)CMSG_DATA(cm);
				for (size_t i = 0; i < count; i++) {
					if (c->rx_fd_count < LWC_IPC_FD_QUEUE_CAP) {
						c->rx_fds[c->rx_fd_count++] = in_fds[i];
					} else {
						close(in_fds[i]);
						fd_overflow = true;
					}
				}
			}
		}
		if (fd_overflow) {
			wlr_log(WLR_ERROR, "IPC SCM_RIGHTS overflow/truncation; disconnecting");
			ipc_disconnect_client(server);
			return 0;
		}

		c->rx_len += (size_t)n;
		if (!process_rx_frames(c)) {
			ipc_disconnect_client(server);
			return 0;
		}
		if (server->ipc_client != c) {
			return 0;
		}
	}
	return 0;
}

static int handle_ipc_accept(int fd, uint32_t mask, void *data) {
	struct lwc_server *server = data;
	(void)mask;

	for (;;) {
		int cfd = accept4(fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
		if (cfd < 0) {
			if (errno == EINTR) {
				continue;
			}
			if (errno == EAGAIN || errno == EWOULDBLOCK) {
				break;
			}
			wlr_log(WLR_ERROR, "IPC accept4 failed: %s", strerror(errno));
			break;
		}

		struct ucred cred;
		socklen_t cred_len = sizeof(cred);
		if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &cred_len) != 0) {
			wlr_log(WLR_ERROR, "IPC SO_PEERCRED failed: %s", strerror(errno));
			close(cfd);
			continue;
		}
		if (!peer_uid_allowed(cred.uid)) {
			wlr_log(WLR_ERROR, "Rejected unauthorized IPC peer pid=%d uid=%u gid=%u",
				(int)cred.pid, (unsigned)cred.uid, (unsigned)cred.gid);
			close(cfd);
			continue;
		}

		if (server->ipc_client) {
			wlr_log(WLR_INFO, "Replacing existing IPC client with new peer pid=%d uid=%u",
				(int)cred.pid, (unsigned)cred.uid);
			ipc_disconnect_client(server);
		}

		struct lwc_ipc_client *c = calloc(1, sizeof(*c));
		if (!c) {
			close(cfd);
			continue;
		}
		c->server = server;
		c->fd = cfd;
		c->rx_cap = LINUX_WM_FRAME_HEADER_SIZE + LINUX_WM_MAX_PAYLOAD;
		c->rx_buf = malloc(c->rx_cap);
		if (!c->rx_buf) {
			close(cfd);
			free(c);
			continue;
		}
		for (size_t i = 0; i < LWC_IPC_FD_QUEUE_CAP; i++) {
			c->rx_fds[i] = -1;
		}

		c->read_source = wl_event_loop_add_fd(
			server->event_loop, cfd, WL_EVENT_READABLE,
			handle_ipc_client_readable, c);
		if (!c->read_source) {
			free(c->rx_buf);
			close(cfd);
			free(c);
			continue;
		}

		server->ipc_client = c;
		wlr_log(WLR_INFO, "Authorized Android IPC peer connected (pid=%d uid=%u)",
			(int)cred.pid, (unsigned)cred.uid);

		lwc_ipc_send_hello(server);
		lwc_window_notify_mapped_all(server);
		lwc_ime_replay_state(server);
	}
	return 0;
}

bool lwc_ipc_init(struct lwc_server *server) {
	ensure_parent_dir(server->socket_path);

	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		wlr_log(WLR_ERROR, "socket(AF_UNIX) failed: %s", strerror(errno));
		return false;
	}

	struct sockaddr_un addr;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	size_t path_len = strlen(server->socket_path);
	if (path_len >= sizeof(addr.sun_path)) {
		wlr_log(WLR_ERROR, "IPC socket path too long: %s", server->socket_path);
		close(fd);
		return false;
	}
	memcpy(addr.sun_path, server->socket_path, path_len + 1);

	unlink(server->socket_path);
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
		wlr_log(WLR_ERROR, "bind('%s') failed: %s", server->socket_path, strerror(errno));
		close(fd);
		return false;
	}
	if (chmod(server->socket_path, 0660) != 0) {
		wlr_log(WLR_ERROR, "chmod('%s', 0660) failed: %s", server->socket_path, strerror(errno));
		close(fd);
		unlink(server->socket_path);
		return false;
	}
	if (listen(fd, 4) != 0) {
		wlr_log(WLR_ERROR, "listen('%s') failed: %s", server->socket_path, strerror(errno));
		close(fd);
		unlink(server->socket_path);
		return false;
	}

	server->ipc_listen_fd = fd;
	server->ipc_accept_source = wl_event_loop_add_fd(
		server->event_loop, fd, WL_EVENT_READABLE, handle_ipc_accept, server);
	if (!server->ipc_accept_source) {
		close(fd);
		unlink(server->socket_path);
		server->ipc_listen_fd = -1;
		return false;
	}
	return true;
}

void lwc_ipc_finish(struct lwc_server *server) {
	ipc_disconnect_client(server);
	if (server->ipc_accept_source) {
		wl_event_source_remove(server->ipc_accept_source);
		server->ipc_accept_source = NULL;
	}
	if (server->ipc_listen_fd >= 0) {
		close(server->ipc_listen_fd);
		server->ipc_listen_fd = -1;
		unlink(server->socket_path);
	}
}
