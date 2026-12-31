#include "lwc.h"

#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/render/pass.h>
#include <wlr/render/wlr_texture.h>

/* ============================================================================
 * Custom Zero-Copy DMA-BUF wlr_buffer (wraps Android AHardwareBuffer DMA-BUF)
 * ============================================================================ */

struct lwc_dmabuf_buffer {
	struct wlr_buffer base;
	struct wlr_dmabuf_attributes dmabuf;
};

static void dmabuf_buf_destroy(struct wlr_buffer *wlr_buf) {
	struct lwc_dmabuf_buffer *buf = wl_container_of(wlr_buf, buf, base);
	wlr_dmabuf_attributes_finish(&buf->dmabuf);
	free(buf);
}

static bool dmabuf_buf_get_dmabuf(struct wlr_buffer *wlr_buf,
		struct wlr_dmabuf_attributes *attribs) {
	struct lwc_dmabuf_buffer *buf = wl_container_of(wlr_buf, buf, base);
	*attribs = buf->dmabuf;
	return true;
}

static const struct wlr_buffer_impl dmabuf_buf_impl = {
	.destroy = dmabuf_buf_destroy,
	.get_dmabuf = dmabuf_buf_get_dmabuf,
};

static struct wlr_buffer *create_dmabuf_buffer(int width, int height,
		const struct lwc_slot_desc *desc) {
	if (!desc || width <= 0 || height <= 0 ||
			desc->n_planes == 0 || desc->n_planes > LINUX_WM_MAX_DMABUF_PLANES) {
		return NULL;
	}
	struct lwc_dmabuf_buffer *buf = calloc(1, sizeof(*buf));
	if (!buf) {
		return NULL;
	}
	buf->dmabuf.width = width;
	buf->dmabuf.height = height;
	buf->dmabuf.format = desc->drm_fourcc;
	buf->dmabuf.modifier = desc->modifier;
	buf->dmabuf.n_planes = (int)desc->n_planes;
	for (uint32_t i = 0; i < LINUX_WM_MAX_DMABUF_PLANES; i++) {
		buf->dmabuf.fd[i] = -1;
	}
	for (uint32_t i = 0; i < desc->n_planes; i++) {
		int dup_fd = fcntl(desc->fd[i], F_DUPFD_CLOEXEC, 0);
		if (dup_fd < 0) {
			wlr_log(WLR_ERROR, "Failed to dup DMA-BUF fd for slot %u plane %u: %s",
				desc->slot_id, i, strerror(errno));
			wlr_dmabuf_attributes_finish(&buf->dmabuf);
			free(buf);
			return NULL;
		}
		buf->dmabuf.fd[i] = dup_fd;
		buf->dmabuf.stride[i] = desc->stride[i];
		buf->dmabuf.offset[i] = desc->offset[i];
	}
	wlr_buffer_init(&buf->base, &dmabuf_buf_impl, width, height);
	return &buf->base;
}

/* ============================================================================
 * Custom SHM Fallback wlr_buffer (wraps memfd / ashmem)
 * ============================================================================ */

struct lwc_shm_buffer {
	struct wlr_buffer base;
	int fd;
	void *map_ptr;
	size_t map_size;
	uint32_t drm_fourcc;
	uint32_t stride;
	uint32_t offset;
};

static void shm_buf_destroy(struct wlr_buffer *wlr_buf) {
	struct lwc_shm_buffer *buf = wl_container_of(wlr_buf, buf, base);
	if (buf->map_ptr && buf->map_ptr != MAP_FAILED) {
		munmap(buf->map_ptr, buf->map_size);
	}
	if (buf->fd >= 0) {
		close(buf->fd);
	}
	free(buf);
}

static bool shm_buf_get_shm(struct wlr_buffer *wlr_buf,
		struct wlr_shm_attributes *attribs) {
	struct lwc_shm_buffer *buf = wl_container_of(wlr_buf, buf, base);
	attribs->fd = buf->fd;
	attribs->format = buf->drm_fourcc;
	attribs->width = wlr_buf->width;
	attribs->height = wlr_buf->height;
	attribs->stride = (int)buf->stride;
	attribs->offset = (off_t)buf->offset;
	return true;
}

static bool shm_buf_begin_data_ptr_access(struct wlr_buffer *wlr_buf, uint32_t flags,
		void **data, uint32_t *format, size_t *stride) {
	struct lwc_shm_buffer *buf = wl_container_of(wlr_buf, buf, base);
	(void)flags;
	*data = (uint8_t *)buf->map_ptr + buf->offset;
	*format = buf->drm_fourcc;
	*stride = buf->stride;
	return true;
}

static void shm_buf_end_data_ptr_access(struct wlr_buffer *wlr_buf) {
	(void)wlr_buf;
}

static const struct wlr_buffer_impl shm_buf_impl = {
	.destroy = shm_buf_destroy,
	.get_shm = shm_buf_get_shm,
	.begin_data_ptr_access = shm_buf_begin_data_ptr_access,
	.end_data_ptr_access = shm_buf_end_data_ptr_access,
};

static struct wlr_buffer *create_shm_buffer(int width, int height,
		const struct lwc_slot_desc *desc) {
	if (!desc || width <= 0 || height <= 0 || desc->n_planes < 1 || desc->fd[0] < 0) {
		return NULL;
	}
	uint32_t stride = desc->stride[0];
	uint32_t offset = desc->offset[0];
	if (stride < (uint32_t)width * 4u) {
		return NULL;
	}
	uint64_t required = (uint64_t)offset + (uint64_t)stride * (uint64_t)height;

	struct stat st;
	if (fstat(desc->fd[0], &st) != 0 || st.st_size < 0 || (uint64_t)st.st_size < required) {
		wlr_log(WLR_ERROR, "SHM buffer fd too small (size=%lld need=%llu)",
			(long long)st.st_size, (unsigned long long)required);
		return NULL;
	}

	int dup_fd = fcntl(desc->fd[0], F_DUPFD_CLOEXEC, 0);
	if (dup_fd < 0) {
		return NULL;
	}
	size_t map_size = (size_t)st.st_size;
	void *ptr = mmap(NULL, map_size, PROT_READ | PROT_WRITE, MAP_SHARED, dup_fd, 0);
	if (ptr == MAP_FAILED) {
		wlr_log(WLR_ERROR, "mmap SHM slot %u failed: %s", desc->slot_id, strerror(errno));
		close(dup_fd);
		return NULL;
	}

	struct lwc_shm_buffer *buf = calloc(1, sizeof(*buf));
	if (!buf) {
		munmap(ptr, map_size);
		close(dup_fd);
		return NULL;
	}
	buf->fd = dup_fd;
	buf->map_ptr = ptr;
	buf->map_size = map_size;
	buf->drm_fourcc = desc->drm_fourcc ? desc->drm_fourcc : DRM_FORMAT_ABGR8888;
	buf->stride = stride;
	buf->offset = offset;
	wlr_buffer_init(&buf->base, &shm_buf_impl, width, height);
	return &buf->base;
}

/* ============================================================================
 * Subsurface Commit Tracking (ensures video / browser subsurfaces repaint)
 * ============================================================================ */

static void attach_subsurface_tracker(struct lwc_target *target, struct wlr_surface *surface);

static struct lwc_subsurface_tracker *find_tracker(struct lwc_target *target,
		struct wlr_surface *surface) {
	struct lwc_subsurface_tracker *tr;
	wl_list_for_each(tr, &target->subsurfaces, link) {
		if (tr->surface == surface) {
			return tr;
		}
	}
	return NULL;
}

static void destroy_tracker(struct lwc_subsurface_tracker *tr) {
	wl_list_remove(&tr->commit.link);
	wl_list_remove(&tr->new_subsurface.link);
	wl_list_remove(&tr->destroy.link);
	wl_list_remove(&tr->link);
	free(tr);
}

static void handle_tracker_commit(struct wl_listener *listener, void *data) {
	struct lwc_subsurface_tracker *tr = wl_container_of(listener, tr, commit);
	(void)data;
	lwc_target_mark_dirty(tr->target);
}

static void handle_tracker_new_subsurface(struct wl_listener *listener, void *data) {
	struct lwc_subsurface_tracker *tr = wl_container_of(listener, tr, new_subsurface);
	struct wlr_subsurface *sub = data;
	if (sub && sub->surface) {
		attach_subsurface_tracker(tr->target, sub->surface);
	}
}

static void handle_tracker_destroy(struct wl_listener *listener, void *data) {
	struct lwc_subsurface_tracker *tr = wl_container_of(listener, tr, destroy);
	(void)data;
	destroy_tracker(tr);
}

static void attach_subsurface_tracker(struct lwc_target *target, struct wlr_surface *surface) {
	if (!target || !surface || find_tracker(target, surface)) {
		return;
	}
	struct lwc_subsurface_tracker *tr = calloc(1, sizeof(*tr));
	if (!tr) {
		return;
	}
	tr->target = target;
	tr->surface = surface;
	tr->commit.notify = handle_tracker_commit;
	wl_signal_add(&surface->events.commit, &tr->commit);
	tr->new_subsurface.notify = handle_tracker_new_subsurface;
	wl_signal_add(&surface->events.new_subsurface, &tr->new_subsurface);
	tr->destroy.notify = handle_tracker_destroy;
	wl_signal_add(&surface->events.destroy, &tr->destroy);
	wl_list_insert(&target->subsurfaces, &tr->link);

	/* Also track any existing subsurfaces */
	struct wlr_subsurface *sub;
	wl_list_for_each(sub, &surface->current.subsurfaces_below, current.link) {
		if (sub->surface) {
			attach_subsurface_tracker(target, sub->surface);
		}
	}
	wl_list_for_each(sub, &surface->current.subsurfaces_above, current.link) {
		if (sub->surface) {
			attach_subsurface_tracker(target, sub->surface);
		}
	}
}

void lwc_target_attach_surface(struct lwc_target *target, struct wlr_surface *surface) {
	attach_subsurface_tracker(target, surface);
}

void lwc_target_detach_surfaces(struct lwc_target *target) {
	struct lwc_subsurface_tracker *tr, *tmp;
	wl_list_for_each_safe(tr, tmp, &target->subsurfaces, link) {
		destroy_tracker(tr);
	}
}

/* ============================================================================
 * Swapchain Slot Fence & Lifecycle Management
 * ============================================================================ */

static void lwc_target_try_render(struct lwc_target *target);
static void lwc_target_schedule_render(struct lwc_target *target);

static void slot_clear_fence(struct lwc_swapchain_slot *slot) {
	if (slot->fence_source) {
		wl_event_source_remove(slot->fence_source);
		slot->fence_source = NULL;
	}
	if (slot->release_fence_fd >= 0) {
		close(slot->release_fence_fd);
		slot->release_fence_fd = -1;
	}
}

static void slot_reset(struct lwc_swapchain_slot *slot) {
	slot_clear_fence(slot);
	if (slot->buffer) {
		wlr_buffer_drop(slot->buffer);
		slot->buffer = NULL;
	}
	slot->state = LWC_SLOT_UNUSED;
	slot->is_shm = false;
	slot->slot_id = 0;
}

static int handle_slot_fence_ready(int fd, uint32_t mask, void *data) {
	struct lwc_swapchain_slot *slot = data;
	(void)fd;
	(void)mask;

	slot_clear_fence(slot);
	if (slot->state == LWC_SLOT_WAITING_FENCE) {
		slot->state = LWC_SLOT_IDLE;
		if (slot->target && slot->target->dirty && !slot->target->suspended) {
			lwc_target_schedule_render(slot->target);
		}
	}
	return 0;
}

static void reap_signaled_fences(struct lwc_swapchain *sc) {
	for (uint32_t i = 0; i < sc->num_slots; i++) {
		struct lwc_swapchain_slot *slot = &sc->slots[i];
		if (slot->state == LWC_SLOT_WAITING_FENCE && slot->release_fence_fd >= 0) {
			struct pollfd pfd = {
				.fd = slot->release_fence_fd,
				.events = POLLIN,
			};
			int rc = poll(&pfd, 1, 0);
			if (rc > 0 || (rc < 0 && errno != EINTR)) {
				slot_clear_fence(slot);
				slot->state = LWC_SLOT_IDLE;
			}
		}
	}
}

static struct lwc_swapchain_slot *acquire_idle_slot(struct lwc_swapchain *sc) {
	if (sc->num_slots == 0) {
		return NULL;
	}
	reap_signaled_fences(sc);

	for (uint32_t k = 0; k < sc->num_slots; k++) {
		uint32_t idx = (sc->next_slot_hint + k) % sc->num_slots;
		if (sc->slots[idx].state == LWC_SLOT_IDLE && sc->slots[idx].buffer != NULL) {
			sc->next_slot_hint = (idx + 1) % sc->num_slots;
			return &sc->slots[idx];
		}
	}
	return NULL;
}

/* ============================================================================
 * Scene-Tree-to-Swapchain-Buffer Zero-Copy GPU Rendering
 * ============================================================================ */

#define LWC_MAX_TEMP_TEXTURES 64

struct render_pass_ctx {
	struct lwc_server *server;
	struct lwc_target *target;
	struct wlr_render_pass *pass;
	int root_x;
	int root_y;
	int buf_w;
	int buf_h;
	double coord_scale;
	pixman_region32_t clip;
	struct wlr_drm_syncobj_timeline *signal_timeline;
	uint64_t signal_point;
	struct wlr_texture *temp_textures[LWC_MAX_TEMP_TEXTURES];
	size_t temp_texture_count;
	int rendered_nodes;
};

static void render_scene_buffer_cb(struct wlr_scene_buffer *sbuf, int lx, int ly, void *data) {
	struct render_pass_ctx *ctx = data;
	if (!sbuf || !sbuf->buffer || sbuf->opacity <= 0.0f) {
		return;
	}

	struct wlr_scene_surface *ssurf = wlr_scene_surface_try_from_buffer(sbuf);
	int lw = sbuf->dst_width;
	int lh = sbuf->dst_height;
	if (lw <= 0 || lh <= 0) {
		if (ssurf && ssurf->surface) {
			lw = ssurf->surface->current.width;
			lh = ssurf->surface->current.height;
		} else {
			lw = sbuf->buffer->width;
			lh = sbuf->buffer->height;
		}
	}
	if (lw <= 0 || lh <= 0) {
		return;
	}

	int rel_x = lx - ctx->root_x;
	int rel_y = ly - ctx->root_y;
	double sc = ctx->coord_scale;

	int dx0 = (int)llround((double)rel_x * sc);
	int dy0 = (int)llround((double)rel_y * sc);
	int dx1 = (int)llround((double)(rel_x + lw) * sc);
	int dy1 = (int)llround((double)(rel_y + lh) * sc);
	if (dx1 <= dx0 || dy1 <= dy0) {
		return;
	}
	if (dx1 <= 0 || dy1 <= 0 || dx0 >= ctx->buf_w || dy0 >= ctx->buf_h) {
		return;
	}

	struct wlr_box dst_box = {
		.x = dx0,
		.y = dy0,
		.width = dx1 - dx0,
		.height = dy1 - dy0,
	};

	/* Fast path for wp_single_pixel_buffer_v1 */
	struct wlr_single_pixel_buffer_v1 *spb =
		wlr_single_pixel_buffer_v1_try_from_buffer(sbuf->buffer);
	if (spb) {
		float a = (float)((double)spb->a / (double)UINT32_MAX) * sbuf->opacity;
		struct wlr_render_rect_options ropts = {
			.box = dst_box,
			.color = {
				.r = (float)((double)spb->r / (double)UINT32_MAX) * sbuf->opacity,
				.g = (float)((double)spb->g / (double)UINT32_MAX) * sbuf->opacity,
				.b = (float)((double)spb->b / (double)UINT32_MAX) * sbuf->opacity,
				.a = a,
			},
			.clip = &ctx->clip,
			.blend_mode = (a >= 1.0f)
				? WLR_RENDER_BLEND_MODE_NONE
				: WLR_RENDER_BLEND_MODE_PREMULTIPLIED,
		};
		wlr_render_pass_add_rect(ctx->pass, &ropts);
		ctx->rendered_nodes++;
		return;
	}

	struct wlr_texture *tex = NULL;
	if (ssurf && ssurf->surface) {
		tex = wlr_surface_get_texture(ssurf->surface);
	}
	if (!tex) {
		if (ctx->temp_texture_count >= LWC_MAX_TEMP_TEXTURES) {
			return;
		}
		tex = wlr_texture_from_buffer(ctx->server->renderer, sbuf->buffer);
		if (!tex) {
			return;
		}
		ctx->temp_textures[ctx->temp_texture_count++] = tex;
	}

	struct wlr_fbox src_box = sbuf->src_box;
	if (wlr_fbox_empty(&src_box) && ssurf && ssurf->surface) {
		wlr_surface_get_buffer_source_box(ssurf->surface, &src_box);
	}

	struct wlr_render_texture_options topts = {
		.texture = tex,
		.src_box = src_box,
		.dst_box = dst_box,
		.alpha = (sbuf->opacity < 1.0f) ? &sbuf->opacity : NULL,
		.clip = &ctx->clip,
		.transform = sbuf->transform,
		.filter_mode = sbuf->filter_mode,
		.blend_mode = WLR_RENDER_BLEND_MODE_PREMULTIPLIED,
		.transfer_function = sbuf->transfer_function,
		.color_encoding = sbuf->color_encoding,
		.color_range = sbuf->color_range,
	};

	if (ssurf && ssurf->surface && ctx->server->renderer->features.timeline) {
		struct wlr_linux_drm_syncobj_surface_v1_state *sync_state =
			wlr_linux_drm_syncobj_v1_get_surface_state(ssurf->surface);
		if (sync_state && sync_state->acquire_timeline) {
			topts.wait_timeline = sync_state->acquire_timeline;
			topts.wait_point = sync_state->acquire_point;
			if (ctx->signal_timeline && ctx->signal_point > 0) {
				wlr_linux_drm_syncobj_v1_state_add_release_point(
					sync_state, ctx->signal_timeline, ctx->signal_point,
					ctx->server->event_loop);
			}
		}
	}

	wlr_render_pass_add_texture(ctx->pass, &topts);
	ctx->rendered_nodes++;
}

struct frame_done_ctx {
	struct timespec when;
};

static void send_frame_done_cb(struct wlr_scene_buffer *sbuf, int lx, int ly, void *data) {
	struct frame_done_ctx *ctx = data;
	(void)lx;
	(void)ly;
	if (!sbuf) {
		return;
	}
	struct wlr_scene_surface *ssurf = wlr_scene_surface_try_from_buffer(sbuf);
	if (ssurf && ssurf->surface) {
		wlr_surface_send_frame_done(ssurf->surface, &ctx->when);
	}
}

static void target_send_frame_done(struct lwc_target *target) {
	if (!target || target->suspended || !target->scene_tree) {
		return;
	}
	struct frame_done_ctx ctx;
	clock_gettime(CLOCK_MONOTONIC, &ctx.when);
	wlr_scene_node_for_each_buffer(&target->scene_tree->node, send_frame_done_cb, &ctx);
}

static bool ensure_shm_scratch(struct lwc_target *target, int width, int height) {
	struct lwc_swapchain *sc = &target->swapchain;
	if (sc->shm_scratch && sc->shm_scratch->width == width &&
			sc->shm_scratch->height == height) {
		return true;
	}
	if (sc->shm_scratch) {
		wlr_buffer_drop(sc->shm_scratch);
		sc->shm_scratch = NULL;
	}

	static const uint32_t candidate_fmts[] = {
		DRM_FORMAT_ABGR8888,
		DRM_FORMAT_ARGB8888,
		DRM_FORMAT_XBGR8888,
		DRM_FORMAT_XRGB8888,
	};
	const struct wlr_drm_format_set *tex_fmts = wlr_renderer_get_texture_formats(
		target->server->renderer, WLR_BUFFER_CAP_DMABUF);

	for (size_t i = 0; i < sizeof(candidate_fmts) / sizeof(candidate_fmts[0]); i++) {
		const struct wlr_drm_format *f = tex_fmts
			? wlr_drm_format_set_get(tex_fmts, candidate_fmts[i]) : NULL;
		if (f && f->len > 0) {
			sc->shm_scratch = wlr_allocator_create_buffer(
				target->server->allocator, width, height, f);
			if (sc->shm_scratch) {
				return true;
			}
		}
		uint64_t mod_invalid = DRM_FORMAT_MOD_INVALID;
		struct wlr_drm_format fallback = {
			.format = candidate_fmts[i],
			.len = 1,
			.capacity = 1,
			.modifiers = &mod_invalid,
		};
		sc->shm_scratch = wlr_allocator_create_buffer(
			target->server->allocator, width, height, &fallback);
		if (sc->shm_scratch) {
			return true;
		}
	}
	return false;
}

static bool copy_gpu_buffer_to_shm(struct lwc_server *server,
		struct wlr_buffer *gpu_buf, struct wlr_buffer *shm_buf) {
	void *dst_data = NULL;
	uint32_t dst_fmt = 0;
	size_t dst_stride = 0;
	if (!wlr_buffer_begin_data_ptr_access(shm_buf, WLR_BUFFER_DATA_PTR_ACCESS_WRITE,
			&dst_data, &dst_fmt, &dst_stride)) {
		return false;
	}
	struct wlr_texture *tex = wlr_texture_from_buffer(server->renderer, gpu_buf);
	bool ok = false;
	if (tex) {
		struct wlr_texture_read_pixels_options ropts = {
			.data = dst_data,
			.format = dst_fmt,
			.stride = (uint32_t)dst_stride,
			.dst_x = 0,
			.dst_y = 0,
			.src_box = {0, 0, shm_buf->width, shm_buf->height},
		};
		ok = wlr_texture_read_pixels(tex, &ropts);
		wlr_texture_destroy(tex);
	}
	wlr_buffer_end_data_ptr_access(shm_buf);
	return ok;
}

static void lwc_target_try_render(struct lwc_target *target) {
	if (!target || !target->server || target->server->shutting_down) {
		return;
	}
	if (target->suspended || !target->dirty || !target->scene_tree) {
		return;
	}
	if (!target->server->ipc_client || target->swapchain.num_slots == 0) {
		return;
	}

	struct lwc_swapchain_slot *slot = acquire_idle_slot(&target->swapchain);
	if (!slot) {
		/* All swapchain slots in flight; buffer_release will re-trigger render */
		return;
	}

	int root_x = 0, root_y = 0;
	if (!wlr_scene_node_coords(&target->scene_tree->node, &root_x, &root_y)) {
		return;
	}

	struct lwc_server *server = target->server;
	struct wlr_buffer *render_buf = slot->buffer;
	bool use_shm_readback = false;

	if (slot->is_shm && (server->renderer->render_buffer_caps & WLR_BUFFER_CAP_DATA_PTR) == 0) {
		if (!ensure_shm_scratch(target, target->swapchain.width, target->swapchain.height)) {
			wlr_log(WLR_ERROR, "Failed to allocate GPU scratch buffer for SHM fallback");
			return;
		}
		render_buf = target->swapchain.shm_scratch;
		use_shm_readback = true;
	}

	struct wlr_buffer_pass_options pass_opts = {0};
	bool use_timeline = (!slot->is_shm && server->signal_timeline != NULL &&
		server->renderer->features.timeline);
	uint64_t signal_pt = 0;
	if (use_timeline) {
		signal_pt = ++server->signal_point;
		pass_opts.signal_timeline = server->signal_timeline;
		pass_opts.signal_point = signal_pt;
	}

	struct wlr_render_pass *pass = wlr_renderer_begin_buffer_pass(
		server->renderer, render_buf, &pass_opts);
	if (!pass) {
		wlr_log(WLR_ERROR,
			"wlr_renderer_begin_buffer_pass failed (win=%u popup=%u slot=%u shm=%d)",
			target->win_id, target->popup_id, slot->slot_id, slot->is_shm ? 1 : 0);
		return;
	}

	/* Clear target to transparent before compositing scene nodes */
	struct wlr_render_rect_options clear_opts = {
		.box = {0, 0, target->swapchain.width, target->swapchain.height},
		.color = {0.0f, 0.0f, 0.0f, 0.0f},
		.clip = NULL,
		.blend_mode = WLR_RENDER_BLEND_MODE_NONE,
	};
	wlr_render_pass_add_rect(pass, &clear_opts);

	struct render_pass_ctx rctx = {
		.server = server,
		.target = target,
		.pass = pass,
		.root_x = root_x,
		.root_y = root_y,
		.buf_w = target->swapchain.width,
		.buf_h = target->swapchain.height,
		.coord_scale = target->is_xwayland ? 1.0 : (target->scale > 0.0 ? target->scale : LINUX_WM_DEFAULT_SCALE),
		.signal_timeline = use_timeline ? server->signal_timeline : NULL,
		.signal_point = signal_pt,
		.temp_texture_count = 0,
		.rendered_nodes = 0,
	};
	pixman_region32_init_rect(&rctx.clip, 0, 0, rctx.buf_w, rctx.buf_h);

	wlr_scene_node_for_each_buffer(&target->scene_tree->node, render_scene_buffer_cb, &rctx);

	bool submitted = wlr_render_pass_submit(pass);
	pixman_region32_fini(&rctx.clip);
	for (size_t i = 0; i < rctx.temp_texture_count; i++) {
		wlr_texture_destroy(rctx.temp_textures[i]);
	}

	if (!submitted) {
		wlr_log(WLR_ERROR, "wlr_render_pass_submit failed (win=%u popup=%u)",
			target->win_id, target->popup_id);
		return;
	}

	if (use_shm_readback) {
		if (!copy_gpu_buffer_to_shm(server, render_buf, slot->buffer)) {
			wlr_log(WLR_ERROR, "GPU->SHM readback failed (win=%u popup=%u)",
				target->win_id, target->popup_id);
			return;
		}
	}

	int acquire_fence_fd = -1;
	if (use_timeline) {
		acquire_fence_fd = wlr_drm_syncobj_timeline_export_sync_file(
			server->signal_timeline, signal_pt);
		if (acquire_fence_fd < 0) {
			wlr_log(WLR_DEBUG, "sync_file export unavailable, using implicit sync");
		}
	}

	slot->state = LWC_SLOT_IN_FLIGHT;
	target->dirty = false;

	lwc_ipc_send_frame_ready(server,
		target->win_id, target->popup_id,
		target->swapchain.generation, slot->slot_id,
		target->swapchain.width, target->swapchain.height,
		acquire_fence_fd);

	if (acquire_fence_fd >= 0) {
		close(acquire_fence_fd);
	}

	target_send_frame_done(target);
}

static void handle_render_idle(void *data) {
	struct lwc_target *target = data;
	target->render_idle = NULL;
	lwc_target_try_render(target);
}

static void lwc_target_schedule_render(struct lwc_target *target) {
	if (!target || !target->server || target->server->shutting_down) {
		return;
	}
	if (target->suspended || target->swapchain.num_slots == 0) {
		return;
	}
	if (!target->render_idle) {
		target->render_idle = wl_event_loop_add_idle(
			target->server->event_loop, handle_render_idle, target);
	}
}

static int handle_fallback_frame_timer(void *data) {
	struct lwc_target *target = data;
	if (!target->suspended && target->swapchain.num_slots == 0) {
		/* Keep newly launched apps responsive before Android attaches its first swapchain */
		target_send_frame_done(target);
	}
	return 0;
}

/* ============================================================================
 * Public Target & Swapchain API
 * ============================================================================ */

void lwc_target_init(struct lwc_target *target, struct lwc_server *server,
		uint32_t win_id, uint32_t popup_id, struct wlr_scene_tree *scene_tree,
		bool is_xwayland) {
	memset(target, 0, sizeof(*target));
	target->server = server;
	target->win_id = win_id;
	target->popup_id = popup_id;
	target->scene_tree = scene_tree;
	target->is_xwayland = is_xwayland;
	target->scale = (server && server->last_scale >= 0.5 && server->last_scale <= 6.0)
		? server->last_scale
		: LINUX_WM_DEFAULT_SCALE;
	wl_list_init(&target->subsurfaces);

	for (uint32_t i = 0; i < LINUX_WM_MAX_SWAPCHAIN_SLOTS; i++) {
		target->swapchain.slots[i].target = target;
		target->swapchain.slots[i].release_fence_fd = -1;
	}
	target->fallback_frame_timer = wl_event_loop_add_timer(
		server->event_loop, handle_fallback_frame_timer, target);
}

void lwc_target_teardown_swapchain(struct lwc_target *target) {
	if (!target) {
		return;
	}
	if (target->render_idle) {
		wl_event_source_remove(target->render_idle);
		target->render_idle = NULL;
	}
	for (uint32_t i = 0; i < LINUX_WM_MAX_SWAPCHAIN_SLOTS; i++) {
		slot_reset(&target->swapchain.slots[i]);
	}
	if (target->swapchain.shm_scratch) {
		wlr_buffer_drop(target->swapchain.shm_scratch);
		target->swapchain.shm_scratch = NULL;
	}
	target->swapchain.num_slots = 0;
	target->swapchain.next_slot_hint = 0;
	target->swapchain.width = 0;
	target->swapchain.height = 0;
}

void lwc_target_finish(struct lwc_target *target) {
	if (!target) {
		return;
	}
	lwc_target_detach_surfaces(target);
	lwc_target_teardown_swapchain(target);
	if (target->fallback_frame_timer) {
		wl_event_source_remove(target->fallback_frame_timer);
		target->fallback_frame_timer = NULL;
	}
}

void lwc_target_mark_dirty(struct lwc_target *target) {
	if (!target || !target->server || target->server->shutting_down) {
		return;
	}
	target->dirty = true;
	if (target->suspended) {
		return;
	}
	if (target->swapchain.num_slots > 0) {
		lwc_target_schedule_render(target);
	} else if (target->fallback_frame_timer) {
		wl_event_source_timer_update(target->fallback_frame_timer, 33);
	}
}

void lwc_target_set_suspended(struct lwc_target *target, bool suspended) {
	if (!target) {
		return;
	}
	bool was_suspended = target->suspended;
	target->suspended = suspended;
	if (suspended) {
		if (target->render_idle) {
			wl_event_source_remove(target->render_idle);
			target->render_idle = NULL;
		}
		if (target->fallback_frame_timer) {
			wl_event_source_timer_update(target->fallback_frame_timer, 0);
		}
	} else if (was_suspended) {
		target->dirty = true;
		target_send_frame_done(target);
		lwc_target_schedule_render(target);
	}
}

bool lwc_target_register_swapchain(struct lwc_target *target,
		uint32_t generation, int width, int height, bool is_shm,
		const struct lwc_slot_desc *slots, uint32_t num_slots) {
	if (!target || num_slots > LINUX_WM_MAX_SWAPCHAIN_SLOTS) {
		return false;
	}
	/* Teardown any previous generation cleanly (zero FD leaks) */
	lwc_target_teardown_swapchain(target);
	target->swapchain.generation = generation;

	if (num_slots == 0) {
		wlr_log(WLR_INFO, "Swapchain unregistered (win=%u popup=%u gen=%u)",
			target->win_id, target->popup_id, generation);
		return true;
	}
	if (width <= 0 || height <= 0 || !slots) {
		return false;
	}

	target->swapchain.width = width;
	target->swapchain.height = height;
	target->swapchain.num_slots = num_slots;
	target->swapchain.next_slot_hint = 0;

	for (uint32_t i = 0; i < num_slots; i++) {
		struct lwc_swapchain_slot *s = &target->swapchain.slots[i];
		s->target = target;
		s->slot_id = slots[i].slot_id;
		s->is_shm = is_shm;
		s->release_fence_fd = -1;
		s->fence_source = NULL;
		s->buffer = is_shm
			? create_shm_buffer(width, height, &slots[i])
			: create_dmabuf_buffer(width, height, &slots[i]);
		if (!s->buffer) {
			wlr_log(WLR_ERROR, "Failed to import swapchain slot %u (%s) for win=%u popup=%u",
				slots[i].slot_id, is_shm ? "shm" : "dmabuf",
				target->win_id, target->popup_id);
			lwc_target_teardown_swapchain(target);
			return false;
		}
		s->state = LWC_SLOT_IDLE;
	}

	if (target->fallback_frame_timer) {
		wl_event_source_timer_update(target->fallback_frame_timer, 0);
	}

	wlr_log(WLR_INFO,
		"Swapchain registered: win=%u popup=%u gen=%u %dx%d slots=%u type=%s",
		target->win_id, target->popup_id, generation, width, height,
		num_slots, is_shm ? "shm" : "dmabuf");

	/* Immediately paint current scene contents into slot 0 */
	target->dirty = true;
	if (!target->suspended) {
		lwc_target_schedule_render(target);
	}
	return true;
}

void lwc_target_release_slot(struct lwc_target *target,
		uint32_t generation, uint32_t slot_id, int release_fence_fd) {
	if (!target || target->swapchain.generation != generation) {
		if (release_fence_fd >= 0) {
			close(release_fence_fd);
		}
		return;
	}

	struct lwc_swapchain_slot *slot = NULL;
	for (uint32_t i = 0; i < target->swapchain.num_slots; i++) {
		if (target->swapchain.slots[i].slot_id == slot_id) {
			slot = &target->swapchain.slots[i];
			break;
		}
	}
	if (!slot || slot->state == LWC_SLOT_UNUSED) {
		if (release_fence_fd >= 0) {
			close(release_fence_fd);
		}
		return;
	}

	slot_clear_fence(slot);

	if (release_fence_fd >= 0) {
		/* Check if already signaled before adding an epoll watch */
		struct pollfd pfd = {
			.fd = release_fence_fd,
			.events = POLLIN,
		};
		int rc = poll(&pfd, 1, 0);
		if (rc > 0) {
			close(release_fence_fd);
			slot->state = LWC_SLOT_IDLE;
		} else {
			slot->release_fence_fd = release_fence_fd;
			slot->state = LWC_SLOT_WAITING_FENCE;
			slot->fence_source = wl_event_loop_add_fd(
				target->server->event_loop, release_fence_fd,
				WL_EVENT_READABLE, handle_slot_fence_ready, slot);
			if (slot->fence_source) {
				return;
			}
			/* Fallback: wait synchronously (bounded) so slot isn't stranded */
			poll(&pfd, 1, 50);
			slot_clear_fence(slot);
			slot->state = LWC_SLOT_IDLE;
		}
	} else {
		slot->state = LWC_SLOT_IDLE;
	}

	if (target->dirty && !target->suspended) {
		lwc_target_schedule_render(target);
	}
}
