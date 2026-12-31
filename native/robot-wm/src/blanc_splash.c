#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#ifndef SW_MACHINE_COVER
#define SW_MACHINE_COVER 0x10
#endif

#define DEFAULT_LOGO_PATH "/usr/share/blanc/boot-logo.bmp"
#define BL_OUTER_DIR      "/sys/class/backlight/9ac0000.dsi.0"
#define BL_INNER_DIR      "/sys/class/backlight/9ac3000.dsi.0"
#define SPLASH_TIMEOUT_MS 45000LL

enum panel_orient {
	ORIENT_NORMAL = 0,
	ORIENT_LEFT_UP,
	ORIENT_RIGHT_UP,
	ORIENT_UPSIDE_DOWN,
};

struct bmp_image {
	uint32_t width;
	uint32_t height;
	uint32_t *pixels; /* Top-down XRGB8888 */
};

struct fb_handle {
	uint32_t fb_id;
	uint32_t gem_handle;
	uint32_t width;
	uint32_t height;
	uint32_t pitch;
	uint64_t size;
	uint8_t *map;
};

struct hall_ctx {
	int fd;
	bool has_lid;
	bool has_cover;
	bool lid;
	bool cover;
};

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig) {
	(void)sig;
	g_stop = 1;
}

static int64_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static bool bit_is_set(const uint8_t *bits, size_t len, unsigned int bit) {
	size_t idx = bit / 8u;
	return idx < len && (bits[idx] & (1u << (bit % 8u))) != 0u;
}

static uint16_t rd_le16(const uint8_t *p) {
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8u);
}

static uint32_t rd_le32(const uint8_t *p) {
	return (uint32_t)p[0] |
	       ((uint32_t)p[1] << 8u) |
	       ((uint32_t)p[2] << 16u) |
	       ((uint32_t)p[3] << 24u);
}

static bool load_bmp(const char *path, struct bmp_image *out) {
	memset(out, 0, sizeof(*out));
	FILE *f = fopen(path, "rb");
	if (!f) {
		return false;
	}
	uint8_t hdr[54];
	if (fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr)) {
		fclose(f);
		return false;
	}
	if (hdr[0] != 'B' || hdr[1] != 'M') {
		fclose(f);
		return false;
	}
	uint32_t off = rd_le32(hdr + 10);
	int32_t w = (int32_t)rd_le32(hdr + 18);
	int32_t h_raw = (int32_t)rd_le32(hdr + 22);
	uint16_t bpp = rd_le16(hdr + 28);
	uint32_t comp = rd_le32(hdr + 30);
	bool top_down = (h_raw < 0);
	uint32_t h = (uint32_t)(top_down ? -h_raw : h_raw);

	if (w <= 0 || w > 4096 || h == 0 || h > 4096 || comp != 0u ||
	    (bpp != 24u && bpp != 32u)) {
		fclose(f);
		return false;
	}

	uint32_t bpp_bytes = bpp / 8u;
	size_t row_stride = ((size_t)w * (size_t)bpp_bytes + 3u) & ~3u;
	uint8_t *row = malloc(row_stride);
	uint32_t *pix = calloc((size_t)w * (size_t)h, sizeof(uint32_t));
	if (!row || !pix) {
		free(row);
		free(pix);
		fclose(f);
		return false;
	}

	if (fseek(f, (long)off, SEEK_SET) != 0) {
		free(row);
		free(pix);
		fclose(f);
		return false;
	}

	for (uint32_t y = 0; y < h; y++) {
		if (fread(row, 1, row_stride, f) != row_stride) {
			free(row);
			free(pix);
			fclose(f);
			return false;
		}
		uint32_t dst_y = top_down ? y : (h - 1u - y);
		uint32_t *dst_row = pix + (size_t)dst_y * (size_t)w;
		for (uint32_t x = 0; x < (uint32_t)w; x++) {
			const uint8_t *s = row + (size_t)x * (size_t)bpp_bytes;
			/* BMP pixel order is B, G, R[, A] -> XRGB8888 (0x00RRGGBB) */
			dst_row[x] = ((uint32_t)s[2] << 16u) |
			             ((uint32_t)s[1] << 8u) |
			             (uint32_t)s[0];
		}
	}

	free(row);
	fclose(f);
	out->width = (uint32_t)w;
	out->height = h;
	out->pixels = pix;
	return true;
}

static int read_sysfs_int(const char *dir, const char *file, int fallback) {
	char path[256];
	snprintf(path, sizeof(path), "%s/%s", dir, file);
	FILE *f = fopen(path, "r");
	if (!f) return fallback;
	int v = fallback;
	if (fscanf(f, "%d", &v) != 1) v = fallback;
	fclose(f);
	return v;
}

static void write_sysfs_int(const char *dir, const char *file, int val) {
	char path[256];
	snprintf(path, sizeof(path), "%s/%s", dir, file);
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0) return;
	char buf[32];
	int n = snprintf(buf, sizeof(buf), "%d\n", val);
	if (n > 0) {
		ssize_t ignored = write(fd, buf, (size_t)n);
		(void)ignored;
	}
	close(fd);
}

static void set_backlight_pct(const char *dir, int pct) {
	if (!dir || !dir[0]) return;
	if (pct <= 0) {
		write_sysfs_int(dir, "brightness", 0);
		return;
	}
	write_sysfs_int(dir, "bl_power", 0);
	int max_b = read_sysfs_int(dir, "max_brightness", 15600);
	if (max_b <= 0) max_b = 15600;
	int val = (max_b * pct) / 100;
	if (val < 1) val = 1;
	write_sysfs_int(dir, "brightness", val);
}

static bool try_open_hall(struct hall_ctx *h, const char *path) {
	int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) return false;

	uint8_t ev_bits[8] = {0};
	uint8_t sw_bits[8] = {0};
	if (ioctl(fd, EVIOCGBIT(0, sizeof(ev_bits)), ev_bits) < 0 ||
	    !bit_is_set(ev_bits, sizeof(ev_bits), EV_SW) ||
	    ioctl(fd, EVIOCGBIT(EV_SW, sizeof(sw_bits)), sw_bits) < 0) {
		close(fd);
		return false;
	}
	bool has_lid = bit_is_set(sw_bits, sizeof(sw_bits), SW_LID);
	bool has_cover = bit_is_set(sw_bits, sizeof(sw_bits), SW_MACHINE_COVER);
	if (!has_lid && !has_cover) {
		close(fd);
		return false;
	}
	h->fd = fd;
	h->has_lid = has_lid;
	h->has_cover = has_cover;

	uint8_t sw_state[8] = {0};
	if (ioctl(fd, EVIOCGSW(sizeof(sw_state)), sw_state) == 0) {
		if (has_lid) h->lid = bit_is_set(sw_state, sizeof(sw_state), SW_LID);
		if (has_cover) h->cover = bit_is_set(sw_state, sizeof(sw_state), SW_MACHINE_COVER);
	}
	return true;
}

static void open_hall(struct hall_ctx *h) {
	memset(h, 0, sizeof(*h));
	h->fd = -1;
	if (try_open_hall(h, "/dev/input/by-path/platform-gpio-keys-event")) {
		return;
	}
	DIR *dir = opendir("/dev/input");
	if (!dir) return;
	struct dirent *ent;
	while ((ent = readdir(dir)) != NULL) {
		if (strncmp(ent->d_name, "event", 5) != 0) continue;
		char path[320];
		snprintf(path, sizeof(path), "/dev/input/%s", ent->d_name);
		if (try_open_hall(h, path)) break;
	}
	closedir(dir);
}

static bool hall_is_folded(const struct hall_ctx *h) {
	return h->lid || h->cover;
}

static void connector_name(const drmModeConnector *conn, char *buf, size_t sz) {
	const char *prefix = "Unknown";
	switch (conn->connector_type) {
	case DRM_MODE_CONNECTOR_DSI: prefix = "DSI"; break;
	case DRM_MODE_CONNECTOR_DisplayPort: prefix = "DP"; break;
	case DRM_MODE_CONNECTOR_HDMIA: prefix = "HDMI-A"; break;
	case DRM_MODE_CONNECTOR_eDP: prefix = "eDP"; break;
	default: break;
	}
	snprintf(buf, sz, "%s-%u", prefix, conn->connector_type_id);
}

static enum panel_orient query_panel_orient(int fd, const drmModeConnector *conn, const char *cname) {
	enum panel_orient def = (strcmp(cname, "DSI-2") == 0) ? ORIENT_LEFT_UP : ORIENT_NORMAL;
	drmModeObjectProperties *props = drmModeObjectGetProperties(
		fd, conn->connector_id, DRM_MODE_OBJECT_CONNECTOR);
	if (!props) return def;

	enum panel_orient res = def;
	for (uint32_t i = 0; i < props->count_props; i++) {
		drmModePropertyRes *prop = drmModeGetProperty(fd, props->props[i]);
		if (!prop) continue;
		if (strcmp(prop->name, "panel orientation") == 0) {
			uint64_t val = props->prop_values[i];
			for (int e = 0; e < prop->count_enums; e++) {
				if ((uint64_t)prop->enums[e].value == val) {
					if (strcmp(prop->enums[e].name, "Normal") == 0)
						res = ORIENT_NORMAL;
					else if (strcmp(prop->enums[e].name, "Left Side Up") == 0)
						res = ORIENT_LEFT_UP;
					else if (strcmp(prop->enums[e].name, "Right Side Up") == 0)
						res = ORIENT_RIGHT_UP;
					else if (strcmp(prop->enums[e].name, "Upside Down") == 0)
						res = ORIENT_UPSIDE_DOWN;
					break;
				}
			}
			drmModeFreeProperty(prop);
			break;
		}
		drmModeFreeProperty(prop);
	}
	drmModeFreeObjectProperties(props);
	return res;
}

static void destroy_fb(int fd, struct fb_handle *fb) {
	if (!fb) return;
	if (fb->map && fb->map != MAP_FAILED) {
		munmap(fb->map, (size_t)fb->size);
	}
	if (fb->fb_id) {
		drmModeRmFB(fd, fb->fb_id);
	}
	if (fb->gem_handle) {
		struct drm_mode_destroy_dumb d = { .handle = fb->gem_handle };
		drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &d);
	}
	memset(fb, 0, sizeof(*fb));
}

static bool create_and_draw_fb(int fd, uint32_t phys_w, uint32_t phys_h,
                               enum panel_orient orient,
                               const struct bmp_image *logo,
                               struct fb_handle *out) {
	memset(out, 0, sizeof(*out));
	struct drm_mode_create_dumb creq;
	memset(&creq, 0, sizeof(creq));
	creq.width = phys_w;
	creq.height = phys_h;
	creq.bpp = 32;
	if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0) {
		return false;
	}
	out->gem_handle = creq.handle;
	out->width = phys_w;
	out->height = phys_h;
	out->pitch = creq.pitch;
	out->size = creq.size;

	if (drmModeAddFB(fd, phys_w, phys_h, 24, 32, creq.pitch, creq.handle, &out->fb_id) < 0) {
		destroy_fb(fd, out);
		return false;
	}

	struct drm_mode_map_dumb mreq;
	memset(&mreq, 0, sizeof(mreq));
	mreq.handle = creq.handle;
	if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0) {
		destroy_fb(fd, out);
		return false;
	}
	out->map = mmap(NULL, (size_t)creq.size, PROT_READ | PROT_WRITE,
	                MAP_SHARED, fd, (off_t)mreq.offset);
	if (out->map == MAP_FAILED) {
		out->map = NULL;
		destroy_fb(fd, out);
		return false;
	}

	/* Pure black OLED background */
	memset(out->map, 0, (size_t)creq.size);

	if (logo && logo->pixels && logo->width > 0 && logo->height > 0) {
		bool swap_axes = (orient == ORIENT_LEFT_UP || orient == ORIENT_RIGHT_UP);
		uint32_t log_w = swap_axes ? phys_h : phys_w;
		uint32_t log_h = swap_axes ? phys_w : phys_h;
		int32_t off_x = ((int32_t)log_w - (int32_t)logo->width) / 2;
		int32_t off_y = ((int32_t)log_h - (int32_t)logo->height) / 2;

		for (uint32_t sy = 0; sy < logo->height; sy++) {
			int32_t ly = off_y + (int32_t)sy;
			if (ly < 0 || ly >= (int32_t)log_h) continue;
			const uint32_t *src_row = logo->pixels + (size_t)sy * (size_t)logo->width;
			for (uint32_t sx = 0; sx < logo->width; sx++) {
				uint32_t px_val = src_row[sx];
				if (px_val == 0u) continue;
				int32_t lx = off_x + (int32_t)sx;
				if (lx < 0 || lx >= (int32_t)log_w) continue;

				uint32_t px = 0, py = 0;
				switch (orient) {
				case ORIENT_LEFT_UP:
					px = (uint32_t)ly;
					py = (phys_h - 1u) - (uint32_t)lx;
					break;
				case ORIENT_RIGHT_UP:
					px = (phys_w - 1u) - (uint32_t)ly;
					py = (uint32_t)lx;
					break;
				case ORIENT_UPSIDE_DOWN:
					px = (phys_w - 1u) - (uint32_t)lx;
					py = (phys_h - 1u) - (uint32_t)ly;
					break;
				case ORIENT_NORMAL:
				default:
					px = (uint32_t)lx;
					py = (uint32_t)ly;
					break;
				}
				if (px < phys_w && py < phys_h) {
					uint32_t *dst = (uint32_t *)(out->map + (size_t)py * (size_t)out->pitch);
					dst[px] = px_val;
				}
			}
		}
	}
	return true;
}

static uint32_t find_crtc_for_connector(int fd, drmModeRes *res, drmModeConnector *conn) {
	if (conn->encoder_id) {
		drmModeEncoder *enc = drmModeGetEncoder(fd, conn->encoder_id);
		if (enc) {
			uint32_t cid = enc->crtc_id;
			drmModeFreeEncoder(enc);
			if (cid) return cid;
		}
	}
	for (int i = 0; i < conn->count_encoders; i++) {
		drmModeEncoder *enc = drmModeGetEncoder(fd, conn->encoders[i]);
		if (!enc) continue;
		for (int c = 0; c < res->count_crtcs; c++) {
			if (enc->possible_crtcs & (1u << (unsigned)c)) {
				uint32_t cid = res->crtcs[c];
				drmModeFreeEncoder(enc);
				return cid;
			}
		}
		drmModeFreeEncoder(enc);
	}
	return res->count_crtcs > 0 ? res->crtcs[0] : 0;
}

static const drmModeModeInfo *pick_preferred_mode(const drmModeConnector *conn) {
	if (!conn || conn->count_modes <= 0) return NULL;
	const drmModeModeInfo *best = &conn->modes[0];
	for (int i = 0; i < conn->count_modes; i++) {
		const drmModeModeInfo *m = &conn->modes[i];
		if ((m->type & DRM_MODE_TYPE_PREFERRED) != 0u) {
			if ((best->type & DRM_MODE_TYPE_PREFERRED) == 0u ||
			    m->vrefresh > best->vrefresh) {
				best = m;
			}
		}
	}
	return best;
}

static int open_kms_device(void) {
	for (int attempt = 0; attempt < 120 && !g_stop; attempt++) {
		for (int card = 0; card < 4; card++) {
			char path[32];
			snprintf(path, sizeof(path), "/dev/dri/card%d", card);
			int fd = open(path, O_RDWR | O_CLOEXEC);
			if (fd < 0) continue;
			drmModeRes *res = drmModeGetResources(fd);
			if (res && res->count_connectors > 0 && res->count_crtcs > 0) {
				drmModeFreeResources(res);
				return fd;
			}
			if (res) drmModeFreeResources(res);
			close(fd);
		}
		struct timespec ts = { .tv_sec = 0, .tv_nsec = 50L * 1000000L };
		nanosleep(&ts, NULL);
	}
	return -1;
}

static bool display_on_active_panel(int drm_fd, bool folded,
                                    const struct bmp_image *logo,
                                    struct fb_handle *cur_fb) {
	drmModeRes *res = drmModeGetResources(drm_fd);
	if (!res) return false;

	const char *want_name = folded ? "DSI-1" : "DSI-2";
	drmModeConnector *target = NULL;
	drmModeConnector *fallback = NULL;
	char target_name[32] = {0};

	for (int i = 0; i < res->count_connectors; i++) {
		drmModeConnector *c = drmModeGetConnector(drm_fd, res->connectors[i]);
		if (!c) continue;
		if (c->connection != DRM_MODE_CONNECTED || c->count_modes == 0) {
			drmModeFreeConnector(c);
			continue;
		}
		char cname[32];
		connector_name(c, cname, sizeof(cname));
		if (strcmp(cname, want_name) == 0) {
			target = c;
			snprintf(target_name, sizeof(target_name), "%s", cname);
			break;
		}
		if (!fallback) {
			fallback = c;
		} else {
			drmModeFreeConnector(c);
		}
	}

	if (!target && fallback) {
		target = fallback;
		connector_name(target, target_name, sizeof(target_name));
		fallback = NULL;
	}
	if (fallback) drmModeFreeConnector(fallback);

	if (!target) {
		drmModeFreeResources(res);
		return false;
	}

	/* Enforce blanc single-panel mutual exclusion: blank & disable inactive CRTCs first */
	const char *active_bl = (strcmp(target_name, "DSI-1") == 0) ? BL_OUTER_DIR : BL_INNER_DIR;
	const char *inactive_bl = (strcmp(target_name, "DSI-1") == 0) ? BL_INNER_DIR : BL_OUTER_DIR;
	set_backlight_pct(inactive_bl, 0);

	const drmModeModeInfo *mode = pick_preferred_mode(target);
	uint32_t crtc_id = find_crtc_for_connector(drm_fd, res, target);
	enum panel_orient orient = query_panel_orient(drm_fd, target, target_name);

	for (int c = 0; c < res->count_crtcs; c++) {
		if (res->crtcs[c] == crtc_id) continue;
		drmModeSetCrtc(drm_fd, res->crtcs[c], 0, 0, 0, NULL, 0, NULL);
	}

	struct fb_handle next_fb;
	memset(&next_fb, 0, sizeof(next_fb));
	bool ok = false;
	if (mode && crtc_id &&
	    create_and_draw_fb(drm_fd, mode->hdisplay, mode->vdisplay, orient, logo, &next_fb)) {
		uint32_t conn_id = target->connector_id;
		drmModeModeInfo mode_copy = *mode;
		if (drmModeSetCrtc(drm_fd, crtc_id, next_fb.fb_id, 0, 0,
		                   &conn_id, 1, &mode_copy) == 0) {
			destroy_fb(drm_fd, cur_fb);
			*cur_fb = next_fb;
			set_backlight_pct(active_bl, 35);
			ok = true;
		} else {
			destroy_fb(drm_fd, &next_fb);
		}
	}

	drmModeFreeConnector(target);
	drmModeFreeResources(res);
	return ok;
}

int main(int argc, char *argv[]) {
	const char *logo_path = (argc > 1 && argv[1][0]) ? argv[1] : DEFAULT_LOGO_PATH;

	/*
	 * Follow systemd's Root Storage Daemon / Plymouth convention: setting
	 * argv[0][0] = '@' prevents systemd-switch-root from killing the
	 * initrd splash process during initrd -> rootfs transition, avoiding
	 * a double-restart flash. Preserve comm via PR_SET_NAME for pkill.
	 */
	if (argc > 0 && argv[0] && argv[0][0]) {
		argv[0][0] = '@';
	}
	(void)prctl(PR_SET_NAME, "blanc-splash", 0, 0, 0);

	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);

	struct bmp_image logo;
	(void)load_bmp(logo_path, &logo);

	struct hall_ctx hall;
	open_hall(&hall);

	int drm_fd = open_kms_device();
	if (drm_fd < 0) {
		if (hall.fd >= 0) close(hall.fd);
		free(logo.pixels);
		return 0;
	}

	bool cur_folded = hall_is_folded(&hall);
	struct fb_handle fb;
	memset(&fb, 0, sizeof(fb));
	(void)display_on_active_panel(drm_fd, cur_folded, &logo, &fb);

	int64_t deadline = now_ms() + SPLASH_TIMEOUT_MS;
	while (!g_stop) {
		int64_t rem = deadline - now_ms();
		if (rem <= 0) break;
		int wait_ms = (rem > 250) ? 250 : (int)rem;

		if (hall.fd >= 0) {
			struct pollfd pfd = { .fd = hall.fd, .events = POLLIN, .revents = 0 };
			int pr = poll(&pfd, 1, wait_ms);
			if (pr > 0 && (pfd.revents & POLLIN)) {
				struct input_event evs[16];
				ssize_t n = read(hall.fd, evs, sizeof(evs));
				bool changed = false;
				if (n > 0) {
					size_t cnt = (size_t)n / sizeof(evs[0]);
					for (size_t i = 0; i < cnt; i++) {
						if (evs[i].type == EV_SW) {
							if (evs[i].code == SW_LID) {
								hall.lid = (evs[i].value != 0);
								changed = true;
							} else if (evs[i].code == SW_MACHINE_COVER) {
								hall.cover = (evs[i].value != 0);
								changed = true;
							}
						}
					}
				}
				if (changed) {
					bool next_folded = hall_is_folded(&hall);
					if (next_folded != cur_folded) {
						cur_folded = next_folded;
						(void)display_on_active_panel(drm_fd, cur_folded, &logo, &fb);
					}
				}
			}
		} else {
			struct timespec ts = { .tv_sec = 0, .tv_nsec = (long)wait_ms * 1000000L };
			nanosleep(&ts, NULL);
		}
	}

	destroy_fb(drm_fd, &fb);
	(void)drmDropMaster(drm_fd);
	close(drm_fd);
	if (hall.fd >= 0) close(hall.fd);
	free(logo.pixels);
	return 0;
}
