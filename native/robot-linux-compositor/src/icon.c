#include "lwc.h"

#include <drm_fourcc.h>
#include <stdlib.h>
#include <string.h>

#ifdef HAVE_LIBPNG
#include <png.h>
#endif

static const char b64_table[65] =
	"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static char *base64_encode(const uint8_t *data, size_t len) {
	if (!data || len == 0) {
		return NULL;
	}
	size_t out_len = ((len + 2) / 3) * 4;
	char *out = malloc(out_len + 1);
	if (!out) {
		return NULL;
	}
	size_t i = 0, o = 0;
	while (i < len) {
		uint32_t a = data[i++];
		uint32_t b = (i < len) ? data[i++] : 0;
		uint32_t c = (i < len) ? data[i++] : 0;
		uint32_t triple = (a << 16) | (b << 8) | c;
		out[o++] = b64_table[(triple >> 18) & 0x3F];
		out[o++] = b64_table[(triple >> 12) & 0x3F];
		out[o++] = b64_table[(triple >> 6) & 0x3F];
		out[o++] = b64_table[triple & 0x3F];
	}
	size_t mod = len % 3;
	if (mod == 1) {
		out[out_len - 2] = '=';
		out[out_len - 1] = '=';
	} else if (mod == 2) {
		out[out_len - 1] = '=';
	}
	out[out_len] = '\0';
	return out;
}

#ifdef HAVE_LIBPNG
struct png_mem_buf {
	uint8_t *data;
	size_t len;
	size_t cap;
	bool failed;
};

static void png_mem_write(png_structp png_ptr, png_bytep data, png_size_t length) {
	struct png_mem_buf *buf = png_get_io_ptr(png_ptr);
	if (!buf || buf->failed) {
		return;
	}
	if (buf->len + length > 40000) {
		/* Keep icon PNG comfortably under the 64 KiB JSON frame limit after base64 */
		buf->failed = true;
		return;
	}
	if (buf->len + length > buf->cap) {
		size_t new_cap = buf->cap ? buf->cap * 2 : 4096;
		while (new_cap < buf->len + length) {
			new_cap *= 2;
		}
		uint8_t *next = realloc(buf->data, new_cap);
		if (!next) {
			buf->failed = true;
			return;
		}
		buf->data = next;
		buf->cap = new_cap;
	}
	memcpy(buf->data + buf->len, data, length);
	buf->len += length;
}

static void png_mem_flush(png_structp png_ptr) {
	(void)png_ptr;
}

static uint8_t *downscale_rgba(const uint8_t *src, uint32_t sw, uint32_t sh,
		uint32_t dw, uint32_t dh) {
	if (sw == 0 || sh == 0 || dw == 0 || dh == 0) {
		return NULL;
	}
	uint8_t *dst = calloc((size_t)dw * dh, 4);
	if (!dst) {
		return NULL;
	}
	for (uint32_t y = 0; y < dh; y++) {
		uint32_t sy = (uint32_t)(((uint64_t)y * sh) / dh);
		if (sy >= sh) sy = sh - 1;
		for (uint32_t x = 0; x < dw; x++) {
			uint32_t sx = (uint32_t)(((uint64_t)x * sw) / dw);
			if (sx >= sw) sx = sw - 1;
			memcpy(&dst[(y * dw + x) * 4], &src[(sy * sw + sx) * 4], 4);
		}
	}
	return dst;
}

static bool encode_rgba_png(const uint8_t *rgba, uint32_t w, uint32_t h,
		struct png_mem_buf *out) {
	memset(out, 0, sizeof(*out));
	png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
	if (!png) {
		return false;
	}
	png_infop info = png_create_info_struct(png);
	if (!info) {
		png_destroy_write_struct(&png, NULL);
		return false;
	}
	if (setjmp(png_jmpbuf(png))) {
		png_destroy_write_struct(&png, &info);
		free(out->data);
		memset(out, 0, sizeof(*out));
		return false;
	}

	png_set_write_fn(png, out, png_mem_write, png_mem_flush);
	png_set_IHDR(png, info, w, h, 8, PNG_COLOR_TYPE_RGBA,
		PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
	png_set_compression_level(png, 6);
	png_write_info(png, info);

	for (uint32_t y = 0; y < h && !out->failed; y++) {
		png_write_row(png, (png_const_bytep)(rgba + (size_t)y * w * 4));
	}
	if (!out->failed) {
		png_write_end(png, NULL);
	}
	png_destroy_write_struct(&png, &info);

	if (out->failed || out->len == 0) {
		free(out->data);
		memset(out, 0, sizeof(*out));
		return false;
	}
	return true;
}

char *lwc_icon_encode_rgba_png_b64(const uint8_t *rgba, uint32_t width, uint32_t height) {
	if (!rgba || width == 0 || height == 0 || width > 1024 || height > 1024) {
		return NULL;
	}
	const uint8_t *pixels = rgba;
	uint8_t *scaled = NULL;
	uint32_t w = width;
	uint32_t h = height;

	if (w > 128 || h > 128) {
		uint32_t target = 128;
		if (w >= h) {
			h = (uint32_t)(((uint64_t)h * target) / w);
			if (h < 1) h = 1;
			w = target;
		} else {
			w = (uint32_t)(((uint64_t)w * target) / h);
			if (w < 1) w = 1;
			h = target;
		}
		scaled = downscale_rgba(rgba, width, height, w, h);
		if (!scaled) {
			return NULL;
		}
		pixels = scaled;
	}

	struct png_mem_buf png_buf;
	bool ok = encode_rgba_png(pixels, w, h, &png_buf);
	if (!ok && (w > 64 || h > 64)) {
		uint8_t *small = downscale_rgba(pixels, w, h, w > 64 ? 64 : w, h > 64 ? 64 : h);
		if (small) {
			ok = encode_rgba_png(small, w > 64 ? 64 : w, h > 64 ? 64 : h, &png_buf);
			free(small);
		}
	}
	free(scaled);
	if (!ok) {
		return NULL;
	}

	char *b64 = base64_encode(png_buf.data, png_buf.len);
	free(png_buf.data);
	return b64;
}
#else
char *lwc_icon_encode_rgba_png_b64(const uint8_t *rgba, uint32_t width, uint32_t height) {
	(void)rgba;
	(void)width;
	(void)height;
	return NULL;
}
#endif

char *lwc_icon_encode_argb32_png_b64(const uint32_t *argb, uint32_t width, uint32_t height) {
	if (!argb || width == 0 || height == 0 || width > 1024 || height > 1024) {
		return NULL;
	}
	size_t n = (size_t)width * height;
	uint8_t *rgba = malloc(n * 4);
	if (!rgba) {
		return NULL;
	}
	for (size_t i = 0; i < n; i++) {
		uint32_t px = argb[i];
		rgba[i * 4 + 0] = (uint8_t)((px >> 16) & 0xFFu); /* R */
		rgba[i * 4 + 1] = (uint8_t)((px >> 8) & 0xFFu);  /* G */
		rgba[i * 4 + 2] = (uint8_t)(px & 0xFFu);         /* B */
		rgba[i * 4 + 3] = (uint8_t)((px >> 24) & 0xFFu); /* A */
	}
	char *b64 = lwc_icon_encode_rgba_png_b64(rgba, width, height);
	free(rgba);
	return b64;
}

char *lwc_icon_from_wlr_buffer_b64(struct wlr_buffer *buffer) {
	if (!buffer || buffer->width <= 0 || buffer->height <= 0 ||
			buffer->width > 1024 || buffer->height > 1024) {
		return NULL;
	}
	void *data = NULL;
	uint32_t format = 0;
	size_t stride = 0;
	if (!wlr_buffer_begin_data_ptr_access(buffer, WLR_BUFFER_DATA_PTR_ACCESS_READ,
			&data, &format, &stride)) {
		return NULL;
	}

	uint32_t w = (uint32_t)buffer->width;
	uint32_t h = (uint32_t)buffer->height;
	uint8_t *rgba = malloc((size_t)w * h * 4);
	char *b64 = NULL;

	if (rgba) {
		bool supported = true;
		for (uint32_t y = 0; y < h && supported; y++) {
			const uint8_t *row = (const uint8_t *)data + (size_t)y * stride;
			uint8_t *dst = rgba + (size_t)y * w * 4;
			for (uint32_t x = 0; x < w; x++) {
				const uint8_t *p = row + x * 4;
				uint8_t *d = dst + x * 4;
				switch (format) {
				case DRM_FORMAT_ARGB8888:
					/* Little-endian memory order: B, G, R, A (premultiplied in Wayland) */
					d[0] = p[2];
					d[1] = p[1];
					d[2] = p[0];
					d[3] = p[3];
					break;
				case DRM_FORMAT_XRGB8888:
					d[0] = p[2];
					d[1] = p[1];
					d[2] = p[0];
					d[3] = 255;
					break;
				case DRM_FORMAT_ABGR8888:
					d[0] = p[0];
					d[1] = p[1];
					d[2] = p[2];
					d[3] = p[3];
					break;
				case DRM_FORMAT_XBGR8888:
					d[0] = p[0];
					d[1] = p[1];
					d[2] = p[2];
					d[3] = 255;
					break;
				default:
					supported = false;
					break;
				}
			}
		}
		if (supported) {
			b64 = lwc_icon_encode_rgba_png_b64(rgba, w, h);
		}
		free(rgba);
	}

	wlr_buffer_end_data_ptr_access(buffer);
	return b64;
}
