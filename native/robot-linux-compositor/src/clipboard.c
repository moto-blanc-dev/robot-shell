#include "lwc.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ============================================================================
 * Android -> Linux Custom wlr_data_source
 * ============================================================================ */

struct lwc_android_clip_source {
	struct wlr_data_source base;
	char *text;
	size_t len;
};

struct lwc_clip_writer {
	int fd;
	char *data;
	size_t len;
	size_t offset;
	struct wl_event_source *source;
};

static int handle_clip_writer_writable(int fd, uint32_t mask, void *data) {
	struct lwc_clip_writer *w = data;
	if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
		goto done;
	}
	while (w->offset < w->len) {
		ssize_t n = write(fd, w->data + w->offset, w->len - w->offset);
		if (n > 0) {
			w->offset += (size_t)n;
			continue;
		}
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			return 0;
		}
		break;
	}
done:
	if (w->source) {
		wl_event_source_remove(w->source);
	}
	close(w->fd);
	free(w->data);
	free(w);
	return 0;
}

static struct lwc_server *g_clip_server = NULL;

static void android_clip_send(struct wlr_data_source *wlr_src, const char *mime_type, int32_t fd) {
	struct lwc_android_clip_source *src = wl_container_of(wlr_src, src, base);
	(void)mime_type;

	if (!src->text || src->len == 0) {
		close(fd);
		return;
	}

	int flags = fcntl(fd, F_GETFL, 0);
	if (flags >= 0) {
		fcntl(fd, F_SETFL, flags | O_NONBLOCK);
	}

	size_t off = 0;
	while (off < src->len) {
		ssize_t n = write(fd, src->text + off, src->len - off);
		if (n > 0) {
			off += (size_t)n;
			continue;
		}
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
				g_clip_server && g_clip_server->event_loop) {
			struct lwc_clip_writer *w = calloc(1, sizeof(*w));
			if (w) {
				w->fd = fd;
				w->len = src->len - off;
				w->data = malloc(w->len);
				if (w->data) {
					memcpy(w->data, src->text + off, w->len);
					w->source = wl_event_loop_add_fd(
						g_clip_server->event_loop, fd, WL_EVENT_WRITABLE,
						handle_clip_writer_writable, w);
					if (w->source) {
						return; /* Async writer now owns fd */
					}
					free(w->data);
				}
				free(w);
			}
		}
		break;
	}
	close(fd);
}

static void android_clip_destroy(struct wlr_data_source *wlr_src) {
	struct lwc_android_clip_source *src = wl_container_of(wlr_src, src, base);
	free(src->text);
	free(src);
}

static const struct wlr_data_source_impl android_clip_source_impl = {
	.send = android_clip_send,
	.destroy = android_clip_destroy,
};

static void add_mime_unique(struct wl_array *mimes, const char *mime) {
	if (!mime || !mime[0]) {
		return;
	}
	char **p;
	wl_array_for_each(p, mimes) {
		if (*p && strcmp(*p, mime) == 0) {
			return;
		}
	}
	char *dup = strdup(mime);
	if (!dup) {
		return;
	}
	char **slot = wl_array_add(mimes, sizeof(char *));
	if (!slot) {
		free(dup);
		return;
	}
	*slot = dup;
}

void lwc_clipboard_set_from_android(struct lwc_server *server,
		const char *const *mime_types, size_t num_mimes, const char *text) {
	if (!server || !server->seat) {
		return;
	}
	struct lwc_android_clip_source *src = calloc(1, sizeof(*src));
	if (!src) {
		return;
	}
	wlr_data_source_init(&src->base, &android_clip_source_impl);
	src->text = strdup(text ? text : "");
	src->len = src->text ? strlen(src->text) : 0;

	/* Standard Wayland & X11 text MIME types so both Wayland & XWayland apps can paste */
	add_mime_unique(&src->base.mime_types, "text/plain;charset=utf-8");
	add_mime_unique(&src->base.mime_types, "text/plain");
	add_mime_unique(&src->base.mime_types, "UTF8_STRING");
	add_mime_unique(&src->base.mime_types, "STRING");
	add_mime_unique(&src->base.mime_types, "TEXT");
	for (size_t i = 0; i < num_mimes; i++) {
		add_mime_unique(&src->base.mime_types, mime_types[i]);
	}

	wlr_seat_set_selection(server->seat, &src->base,
		wl_display_next_serial(server->wl_display));
}

/* ============================================================================
 * Linux -> Android Async Selection Reader
 * ============================================================================ */

static void clip_reader_destroy(struct lwc_clipboard_reader *r) {
	if (!r) {
		return;
	}
	if (r->server && r->server->clip_reader == r) {
		r->server->clip_reader = NULL;
	}
	if (r->source) {
		wl_event_source_remove(r->source);
	}
	if (r->timeout) {
		wl_event_source_remove(r->timeout);
	}
	if (r->fd >= 0) {
		close(r->fd);
	}
	for (size_t i = 0; i < r->num_mimes; i++) {
		free(r->mime_types[i]);
	}
	free(r->mime_types);
	free(r->buf);
	free(r);
}

static void clip_reader_finish_and_send(struct lwc_clipboard_reader *r) {
	struct lwc_server *server = r->server;
	if (r->buf) {
		r->buf[r->len] = '\0';
	}
	server->clipboard_serial++;
	lwc_ipc_send_clipboard_changed(server,
		(const char *const *)r->mime_types, r->num_mimes,
		r->buf ? r->buf : "", server->clipboard_serial);
	clip_reader_destroy(r);
}

static int handle_clip_reader_timeout(void *data) {
	struct lwc_clipboard_reader *r = data;
	if (r->len > 0) {
		clip_reader_finish_and_send(r);
	} else {
		clip_reader_destroy(r);
	}
	return 0;
}

static int handle_clip_reader_readable(int fd, uint32_t mask, void *data) {
	struct lwc_clipboard_reader *r = data;

	for (;;) {
		if (r->len >= LINUX_WM_CLIPBOARD_MAX_BYTES) {
			clip_reader_finish_and_send(r);
			return 0;
		}
		if (r->len + 1024 >= r->cap) {
			size_t new_cap = r->cap ? r->cap * 2 : 4096;
			if (new_cap > LINUX_WM_CLIPBOARD_MAX_BYTES + 1) {
				new_cap = LINUX_WM_CLIPBOARD_MAX_BYTES + 1;
			}
			char *nb = realloc(r->buf, new_cap);
			if (!nb) {
				clip_reader_destroy(r);
				return 0;
			}
			r->buf = nb;
			r->cap = new_cap;
		}
		size_t avail = (r->cap - 1) - r->len;
		ssize_t n = read(fd, r->buf + r->len, avail);
		if (n > 0) {
			r->len += (size_t)n;
			continue;
		}
		if (n == 0) {
			clip_reader_finish_and_send(r);
			return 0;
		}
		if (errno == EINTR) {
			continue;
		}
		if (errno == EAGAIN || errno == EWOULDBLOCK) {
			break;
		}
		clip_reader_destroy(r);
		return 0;
	}

	if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
		clip_reader_finish_and_send(r);
	}
	return 0;
}

static const char *pick_best_text_mime(const struct wl_array *mime_types) {
	static const char *const preferred[] = {
		"text/plain;charset=utf-8",
		"UTF8_STRING",
		"text/plain",
		"STRING",
		"TEXT",
	};
	for (size_t k = 0; k < sizeof(preferred) / sizeof(preferred[0]); k++) {
		char **p;
		wl_array_for_each(p, mime_types) {
			if (*p && strcmp(*p, preferred[k]) == 0) {
				return *p;
			}
		}
	}
	return NULL;
}

static void handle_request_set_selection(struct wl_listener *listener, void *data) {
	struct lwc_server *server = wl_container_of(listener, server, request_set_selection);
	struct wlr_seat_request_set_selection_event *ev = data;
	wlr_seat_set_selection(server->seat, ev->source, ev->serial);
}

static void handle_set_selection(struct wl_listener *listener, void *data) {
	struct lwc_server *server = wl_container_of(listener, server, set_selection);
	(void)data;

	struct wlr_data_source *src = server->seat->selection_source;
	if (!src || src->impl == &android_clip_source_impl) {
		/* Ignore cleared selection or our own Android-originated selection (no feedback loop!) */
		return;
	}
	if (!server->ipc_client) {
		return;
	}

	const char *chosen = pick_best_text_mime(&src->mime_types);
	if (!chosen) {
		return;
	}

	if (server->clip_reader) {
		clip_reader_destroy(server->clip_reader);
	}

	int fds[2] = {-1, -1};
	if (pipe2(fds, O_CLOEXEC | O_NONBLOCK) != 0) {
		return;
	}

	struct lwc_clipboard_reader *r = calloc(1, sizeof(*r));
	if (!r) {
		close(fds[0]);
		close(fds[1]);
		return;
	}
	r->server = server;
	r->fd = fds[0];

	size_t count = src->mime_types.size / sizeof(char *);
	if (count > 0) {
		if (count > 16) count = 16;
		r->mime_types = calloc(count, sizeof(char *));
		if (r->mime_types) {
			size_t idx = 0;
			char **p;
			wl_array_for_each(p, &src->mime_types) {
				if (idx >= count) break;
				if (*p) {
					r->mime_types[idx++] = strdup(*p);
				}
			}
			r->num_mimes = idx;
		}
	}

	r->source = wl_event_loop_add_fd(server->event_loop, r->fd,
		WL_EVENT_READABLE, handle_clip_reader_readable, r);
	r->timeout = wl_event_loop_add_timer(server->event_loop,
		handle_clip_reader_timeout, r);
	if (!r->source || !r->timeout) {
		close(fds[1]);
		clip_reader_destroy(r);
		return;
	}
	wl_event_source_timer_update(r->timeout, 500);
	server->clip_reader = r;

	/* wlr_data_source_send takes ownership of and closes fds[1] */
	wlr_data_source_send(src, chosen, fds[1]);
}

void lwc_clipboard_init(struct lwc_server *server) {
	g_clip_server = server;
	server->request_set_selection.notify = handle_request_set_selection;
	wl_signal_add(&server->seat->events.request_set_selection, &server->request_set_selection);
	server->set_selection.notify = handle_set_selection;
	wl_signal_add(&server->seat->events.set_selection, &server->set_selection);
}

void lwc_clipboard_finish(struct lwc_server *server) {
	if (server->clip_reader) {
		clip_reader_destroy(server->clip_reader);
	}
	if (server->seat) {
		wl_list_remove(&server->request_set_selection.link);
		wl_list_remove(&server->set_selection.link);
	}
	if (g_clip_server == server) {
		g_clip_server = NULL;
	}
}
