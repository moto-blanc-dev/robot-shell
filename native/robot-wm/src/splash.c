#include "robot_wm.h"

#include <drm_fourcc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/interfaces/wlr_buffer.h>

#define ROBOT_SPLASH_LOGO_PATH "/usr/share/blanc/boot-logo.bmp"

struct splash_pixel_buffer {
	struct wlr_buffer base;
	uint32_t *pixels;
	size_t stride;
};

static void splash_buf_destroy(struct wlr_buffer *wlr_buf) {
	struct splash_pixel_buffer *buf = wl_container_of(wlr_buf, buf, base);
	free(buf->pixels);
	free(buf);
}

static bool splash_buf_begin_data_ptr_access(struct wlr_buffer *wlr_buf, uint32_t flags,
		void **data, uint32_t *format, size_t *stride) {
	struct splash_pixel_buffer *buf = wl_container_of(wlr_buf, buf, base);
	if (flags & WLR_BUFFER_DATA_PTR_ACCESS_WRITE) {
		return false;
	}
	*data = buf->pixels;
	*format = DRM_FORMAT_XRGB8888;
	*stride = buf->stride;
	return true;
}

static void splash_buf_end_data_ptr_access(struct wlr_buffer *wlr_buf) {
	(void)wlr_buf;
}

static const struct wlr_buffer_impl splash_buf_impl = {
	.destroy = splash_buf_destroy,
	.begin_data_ptr_access = splash_buf_begin_data_ptr_access,
	.end_data_ptr_access = splash_buf_end_data_ptr_access,
};

static uint16_t bmp_le16(const uint8_t *p) {
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8u);
}

static uint32_t bmp_le32(const uint8_t *p) {
	return (uint32_t)p[0] |
	       ((uint32_t)p[1] << 8u) |
	       ((uint32_t)p[2] << 16u) |
	       ((uint32_t)p[3] << 24u);
}

static struct wlr_buffer *load_bmp_buffer(const char *path) {
	FILE *f = fopen(path, "rb");
	if (!f) {
		return NULL;
	}
	uint8_t hdr[54];
	if (fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr) ||
			hdr[0] != 'B' || hdr[1] != 'M') {
		fclose(f);
		return NULL;
	}

	uint32_t off = bmp_le32(hdr + 10);
	int32_t w = (int32_t)bmp_le32(hdr + 18);
	int32_t h_raw = (int32_t)bmp_le32(hdr + 22);
	uint16_t bpp = bmp_le16(hdr + 28);
	uint32_t comp = bmp_le32(hdr + 30);
	bool top_down = (h_raw < 0);
	uint32_t h = (uint32_t)(top_down ? -h_raw : h_raw);

	if (w <= 0 || w > 4096 || h == 0 || h > 4096 || comp != 0u ||
			(bpp != 24u && bpp != 32u)) {
		fclose(f);
		return NULL;
	}

	uint32_t bpp_bytes = bpp / 8u;
	size_t row_stride = ((size_t)w * (size_t)bpp_bytes + 3u) & ~3u;
	uint8_t *row = malloc(row_stride);
	uint32_t *pix = calloc((size_t)w * (size_t)h, sizeof(uint32_t));
	if (!row || !pix || fseek(f, (long)off, SEEK_SET) != 0) {
		free(row);
		free(pix);
		fclose(f);
		return NULL;
	}

	for (uint32_t y = 0; y < h; y++) {
		if (fread(row, 1, row_stride, f) != row_stride) {
			free(row);
			free(pix);
			fclose(f);
			return NULL;
		}
		uint32_t dst_y = top_down ? y : (h - 1u - y);
		uint32_t *dst_row = pix + (size_t)dst_y * (size_t)w;
		for (uint32_t x = 0; x < (uint32_t)w; x++) {
			const uint8_t *s = row + (size_t)x * (size_t)bpp_bytes;
			dst_row[x] = ((uint32_t)s[2] << 16u) |
			             ((uint32_t)s[1] << 8u) |
			             (uint32_t)s[0];
		}
	}

	free(row);
	fclose(f);

	struct splash_pixel_buffer *buf = calloc(1, sizeof(*buf));
	if (!buf) {
		free(pix);
		return NULL;
	}
	buf->pixels = pix;
	buf->stride = (size_t)w * sizeof(uint32_t);
	wlr_buffer_init(&buf->base, &splash_buf_impl, w, (int)h);
	return &buf->base;
}

void robot_splash_init(struct robot_server *server) {
	if (!server || server->headless_mode || !server->layer_background) {
		return;
	}
	const char *path = getenv("ROBOT_WM_SPLASH_LOGO");
	if (!path || !path[0]) {
		path = ROBOT_SPLASH_LOGO_PATH;
	}
	struct wlr_buffer *buf = load_bmp_buffer(path);
	if (!buf) {
		wlr_log(WLR_DEBUG, "Boot splash logo not loaded from %s", path);
		return;
	}

	static const float k_black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
	server->splash.bg_rect = wlr_scene_rect_create(server->layer_background, 1, 1, k_black);
	server->splash.logo_node = wlr_scene_buffer_create(server->layer_background, buf);
	server->splash.logo_buf = buf;
	server->splash.active = (server->splash.logo_node != NULL);
	if (!server->splash.active) {
		robot_splash_finish(server);
		return;
	}
	wlr_log(WLR_INFO, "Stage-2 boot splash ready (%dx%d from %s)",
		buf->width, buf->height, path);
}

void robot_splash_arrange(struct robot_server *server) {
	if (!server || !server->splash.active || !server->active_output) {
		return;
	}
	struct robot_output *out = server->active_output;
	int lw = 0, lh = 0;
	robot_output_get_logical_size(out, &lw, &lh);
	if (lw <= 0 || lh <= 0) {
		return;
	}
	if (server->splash.bg_rect) {
		wlr_scene_rect_set_size(server->splash.bg_rect, lw, lh);
		wlr_scene_node_set_position(&server->splash.bg_rect->node,
			out->layout_x, out->layout_y);
		wlr_scene_node_set_enabled(&server->splash.bg_rect->node, true);
	}
	if (server->splash.logo_node && server->splash.logo_buf) {
		int lx = out->layout_x + (lw - server->splash.logo_buf->width) / 2;
		int ly = out->layout_y + (lh - server->splash.logo_buf->height) / 2;
		wlr_scene_node_set_position(&server->splash.logo_node->node, lx, ly);
		wlr_scene_node_set_enabled(&server->splash.logo_node->node, true);
	}
}

void robot_splash_hide(struct robot_server *server) {
	if (!server || !server->splash.active) {
		return;
	}
	wlr_log(WLR_INFO, "First Android frame committed -> dismissing Stage-2 boot splash");
	robot_splash_finish(server);
}

void robot_splash_finish(struct robot_server *server) {
	if (!server) {
		return;
	}
	server->splash.active = false;
	if (server->splash.logo_node) {
		wlr_scene_node_destroy(&server->splash.logo_node->node);
		server->splash.logo_node = NULL;
	}
	if (server->splash.bg_rect) {
		wlr_scene_node_destroy(&server->splash.bg_rect->node);
		server->splash.bg_rect = NULL;
	}
	if (server->splash.logo_buf) {
		wlr_buffer_drop(server->splash.logo_buf);
		server->splash.logo_buf = NULL;
	}
}
