#include "bridge.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <gst/gst.h>
#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/video/video.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_PW_CAMERAS 16
#define MAX_CAM_STREAMS 4
#define CAM_RING_SLOTS 3

typedef struct pw_cam_info {
    int pw_id;
    char id[256];             /* PipeWire node.name (e.g. libcamera_input._base_...) */
    char name[256];           /* Clean UTF-8 node.description */
    char facing[16];          /* "back", "front", "external" */
    int rotation;             /* 0, 90, 180, 270 */
    char sensor[128];         /* Sensor model / nick */
    char libcamera_path[256]; /* api.libcamera.path */
} pw_cam_info_t;

typedef struct cam_stream {
    bool active;
    int stream_id;
    uint64_t owner_client_id;
    bridge_ctx_t *ctx;

    GstElement *pipeline;
    GstElement *appsink;

    pthread_mutex_t lock;
    volatile bool stopping;
    volatile bool streaming;
    volatile bool got_frame;

    char format[16]; /* "RGBA", "NV12", "YUY2" */
    int width;
    int height;
    int stride;
    int uv_offset;
    int uv_stride;
    size_t slot_size;
    int memfd;
    uint8_t *memfd_map;
    size_t memfd_total_size;
    uint64_t frame_seq;

    /* Staging buffer for the very first frame captured before memfd is allocated */
    uint8_t *first_frame;
    size_t first_frame_size;
    /* Scratch buffer owned by GStreamer streaming callback for tight plane packing */
    uint8_t *pack_buf;
    size_t pack_buf_cap;

    /* Pending JPEG capture */
    bool cap_pending;
    char cap_path[512];
    int cap_quality;
    bool cap_done;
    bool cap_ok;
    pthread_cond_t cap_cv;
} cam_stream_t;

struct bridge_cam_mgr {
    pthread_mutex_t lock;
    bool gst_ready;
    int next_stream_id;
    cam_stream_t streams[MAX_CAM_STREAMS];
};

static bool ensure_gst(bridge_cam_mgr_t *mgr) {
    if (!mgr) return false;
    pthread_mutex_lock(&mgr->lock);
    if (!mgr->gst_ready) {
        GError *err = NULL;
        mgr->gst_ready = gst_init_check(NULL, NULL, &err) ? true : false;
        if (err) g_error_free(err);
    }
    bool ok = mgr->gst_ready;
    pthread_mutex_unlock(&mgr->lock);
    return ok;
}

/* =========================================================================
 * Zero-EBUSY PipeWire Camera Enumeration via out-of-process `pw-dump`
 * NEVER calls GstDeviceMonitor("Video/Source") or loads libcamera.so in-process!
 * ========================================================================= */
static bool is_mangled_qmarks(const char *s) {
    if (!s || !s[0]) return true;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p != '?' && !isspace(*p)) return false;
    }
    return true;
}

static bool str_contains_ci(const char *hay, const char *needle) {
    if (!hay || !needle || !needle[0]) return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return true;
    }
    return false;
}

static int camera_sort_rank(const pw_cam_info_t *c) {
    if (!c) return 99;
    if (strcmp(c->facing, "back") == 0) {
        if (str_contains_ci(c->sensor, "lyt828") || str_contains_ci(c->name, "lyt828") ||
            str_contains_ci(c->id, "cci_941b000_i2c-bus_0_camera_1a") ||
            str_contains_ci(c->libcamera_path, "cci@941b000/i2c-bus@0/camera@1a") ||
            str_contains_ci(c->libcamera_path, "camera@1a")) {
            return 0; /* Rear Main (50MP LYT-828) -> Camera ID 0 */
        }
        if (str_contains_ci(c->sensor, "s5kjns") || str_contains_ci(c->name, "s5kjns") ||
            str_contains_ci(c->id, "884000_camera_10") ||
            str_contains_ci(c->libcamera_path, "i2c@884000/camera@10")) {
            return 1; /* Rear Ultra-Wide (S5KJNS) */
        }
        if (str_contains_ci(c->sensor, "lyt600") || str_contains_ci(c->name, "lyt600") ||
            str_contains_ci(c->id, "cci_941b000_i2c-bus_1_camera_10") ||
            str_contains_ci(c->libcamera_path, "cci@941b000/i2c-bus@1/camera@10")) {
            return 2; /* Rear Telephoto (LYT-600) */
        }
        return 5;
    }
    if (strcmp(c->facing, "front") == 0) {
        if (str_contains_ci(c->sensor, "s5k484") || str_contains_ci(c->name, "s5k484") ||
            str_contains_ci(c->id, "cci_941c000_i2c-bus_1_camera_10") ||
            str_contains_ci(c->libcamera_path, "cci@941c000/i2c-bus@1/camera@10")) {
            return 10; /* Inner Front (S5K484F) */
        }
        if (str_contains_ci(c->sensor, "ov32d40") || str_contains_ci(c->name, "ov32d40") ||
            str_contains_ci(c->id, "880000_camera_36") ||
            str_contains_ci(c->libcamera_path, "i2c@880000/camera@36")) {
            return 11; /* Outer Front (OV32D40) */
        }
        return 15;
    }
    return 20;
}

static const char *camera_role_name(const pw_cam_info_t *c) {
    int rank = camera_sort_rank(c);
    switch (rank) {
        case 0: return "rear_main";
        case 1: return "rear_uw";
        case 2: return "rear_tele";
        case 10: return "front_inner";
        case 11: return "front_outer";
        default:
            if (c && strcmp(c->facing, "front") == 0) return "front";
            if (c && strcmp(c->facing, "external") == 0) return "external";
            return "rear";
    }
}

static bool run_pw_dump(sbuf_t *out) {
    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) < 0) return false;

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return false;
    }
    if (pid == 0) {
        dup2(pfd[1], STDOUT_FILENO);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        close(pfd[0]);
        close(pfd[1]);
        setenv("LANG", "C.UTF-8", 1);
        setenv("LC_CTYPE", "C.UTF-8", 1);
        char *argv[] = { "pw-dump", NULL };
        execvp(argv[0], argv);
        _exit(127);
    }

    close(pfd[1]);
    sbuf_init(out, 65536);
    char chunk[8192];
    const size_t max_bytes = 4 * 1024 * 1024;
    for (;;) {
        ssize_t n = read(pfd[0], chunk, sizeof(chunk));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        if (out->len + (size_t)n <= max_bytes) {
            sbuf_append_n(out, chunk, (size_t)n);
        }
    }
    close(pfd[0]);

    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0 || out->len < 2) {
        sbuf_free(out);
        return false;
    }
    return true;
}

static int pw_list_cameras(pw_cam_info_t *out, int max_cams) {
    if (!out || max_cams <= 0) return 0;
    sbuf_t raw;
    if (!run_pw_dump(&raw)) return 0;

    pw_cam_info_t raw_cams[MAX_PW_CAMERAS];
    int raw_count = 0;

    const char *p = json_skip_ws(raw.data);
    if (*p == '[') {
        p++;
        while (*p && raw_count < MAX_PW_CAMERAS) {
            p = json_skip_ws(p);
            if (!*p || *p == ']') break;
            if (*p == ',') { p++; continue; }
            if (*p != '{') { p = json_skip_value(p); continue; }

            const char *obj = p;
            const char *next = json_skip_value(obj);

            char type[128] = {0};
            if (json_get_string(obj, "type", type, sizeof(type)) &&
                strcmp(type, "PipeWire:Interface:Node") == 0) {
                const char *info = json_obj_find_val(obj, "info");
                const char *props = (info && *info == '{')
                    ? json_obj_find_val(info, "props") : NULL;
                if (props && *props == '{') {
                    char mclass[64] = {0};
                    if (json_get_string(props, "media.class", mclass, sizeof(mclass)) &&
                        strcmp(mclass, "Video/Source") == 0) {
                        pw_cam_info_t c;
                        memset(&c, 0, sizeof(c));
                        json_get_int(obj, "id", &c.pw_id);
                        json_get_string(props, "node.name", c.id, sizeof(c.id));
                        json_get_string(props, "node.description", c.name, sizeof(c.name));
                        json_get_string(props, "api.libcamera.path", c.libcamera_path, sizeof(c.libcamera_path));

                        if (!json_get_string(props, "device.product.name", c.sensor, sizeof(c.sensor))) {
                            json_get_string(props, "node.nick", c.sensor, sizeof(c.sensor));
                        }

                        char loc[64] = {0};
                        json_get_string(props, "api.libcamera.location", loc, sizeof(loc));
                        if (strcasecmp(loc, "front") == 0) snprintf(c.facing, sizeof(c.facing), "front");
                        else if (strcasecmp(loc, "external") == 0) snprintf(c.facing, sizeof(c.facing), "external");
                        else if (strcasecmp(loc, "back") == 0) snprintf(c.facing, sizeof(c.facing), "back");
                        else if (strstr(c.name, "front") || strstr(c.name, "Front") || strstr(c.name, "前"))
                            snprintf(c.facing, sizeof(c.facing), "front");
                        else if (strstr(c.name, "external") || strstr(c.name, "External") || strstr(c.name, "外"))
                            snprintf(c.facing, sizeof(c.facing), "external");
                        else snprintf(c.facing, sizeof(c.facing), "back");

                        c.rotation = (strcmp(c.facing, "front") == 0) ? 270 : 90;
                        int rot = 0;
                        char rot_s[16] = {0};
                        if (json_get_int(props, "api.libcamera.rotation", &rot)) {
                            c.rotation = rot;
                        } else if (json_get_string(props, "api.libcamera.rotation", rot_s, sizeof(rot_s)) && rot_s[0]) {
                            c.rotation = atoi(rot_s);
                        }

                        if (is_mangled_qmarks(c.name)) {
                            if (strcmp(c.facing, "front") == 0) snprintf(c.name, sizeof(c.name), "Front Camera");
                            else if (strcmp(c.facing, "external") == 0) snprintf(c.name, sizeof(c.name), "External Camera");
                            else snprintf(c.name, sizeof(c.name), "Back Camera");
                        }
                        if (c.id[0]) raw_cams[raw_count++] = c;
                    }
                }
            }
            p = next;
        }
    }
    sbuf_free(&raw);

    /* Deterministic insertion sort by sensor role & ID (Rear Main = 0) */
    for (int i = 1; i < raw_count; i++) {
        pw_cam_info_t key = raw_cams[i];
        int key_rank = camera_sort_rank(&key);
        int j = i - 1;
        while (j >= 0) {
            int rj = camera_sort_rank(&raw_cams[j]);
            if (rj < key_rank || (rj == key_rank && strcmp(raw_cams[j].id, key.id) <= 0)) {
                break;
            }
            raw_cams[j + 1] = raw_cams[j];
            j--;
        }
        raw_cams[j + 1] = key;
    }

    int out_count = raw_count < max_cams ? raw_count : max_cams;
    for (int i = 0; i < out_count; i++) {
        out[i] = raw_cams[i];
    }
    return out_count;
}

/* =========================================================================
 * JPEG Capture Helper (supports RGBA, NV12, YUY2 cleanly via g_object_set)
 * ========================================================================= */
static bool encode_frame_to_jpeg(const uint8_t *data, size_t data_sz, const char *fmt,
                                 int w, int h, int quality, const char *path) {
    char desc[384];
    snprintf(desc, sizeof(desc),
             "appsrc name=src format=time is-live=false block=true "
             "caps=video/x-raw,format=%s,width=%d,height=%d,framerate=1/1 ! "
             "videoconvert ! jpegenc quality=%d ! filesink name=fsink",
             fmt, w, h, quality);
    GError *err = NULL;
    GstElement *pipe = gst_parse_launch(desc, &err);
    if (!pipe) {
        if (err) g_error_free(err);
        return false;
    }

    GstElement *src = gst_bin_get_by_name(GST_BIN(pipe), "src");
    GstElement *fsink = gst_bin_get_by_name(GST_BIN(pipe), "fsink");
    if (!src || !fsink) {
        if (src) gst_object_unref(src);
        if (fsink) gst_object_unref(fsink);
        gst_object_unref(pipe);
        return false;
    }
    g_object_set(G_OBJECT(fsink), "location", path, NULL);
    gst_object_unref(fsink);

    gst_element_set_state(pipe, GST_STATE_PLAYING);
    GstBuffer *buf = gst_buffer_new_allocate(NULL, data_sz, NULL);
    gst_buffer_fill(buf, 0, data, data_sz);
    gst_app_src_push_buffer(GST_APP_SRC(src), buf);
    gst_app_src_end_of_stream(GST_APP_SRC(src));

    GstBus *bus = gst_element_get_bus(pipe);
    GstMessage *msg = gst_bus_timed_pop_filtered(
        bus, 5 * GST_SECOND, GST_MESSAGE_EOS | GST_MESSAGE_ERROR);
    bool ok = (msg && GST_MESSAGE_TYPE(msg) == GST_MESSAGE_EOS);
    if (msg) gst_message_unref(msg);
    gst_object_unref(bus);
    gst_element_set_state(pipe, GST_STATE_NULL);
    gst_object_unref(src);
    gst_object_unref(pipe);
    return ok;
}

/* =========================================================================
 * GStreamer Appsink Callback -> 3-Slot Packed memfd + NDJSON Notification
 * Uses gst_video_frame_map() to honor GstVideoMeta strides & plane offsets.
 * ========================================================================= */
static bool pack_mapped_video_frame(const GstVideoFrame *vf,
                                    uint8_t **buf_io, size_t *cap_io,
                                    size_t *packed_sz_out,
                                    int *stride_out, int *uv_off_out, int *uv_stride_out) {
    GstVideoFormat vfmt = GST_VIDEO_FRAME_FORMAT(vf);
    int w = GST_VIDEO_FRAME_WIDTH(vf);
    int h = GST_VIDEO_FRAME_HEIGHT(vf);
    if (w <= 0 || h <= 0) return false;

    size_t need = 0;
    int out_stride = 0;
    int out_uv_off = 0;
    int out_uv_stride = 0;

    if (vfmt == GST_VIDEO_FORMAT_NV12) {
        if (GST_VIDEO_FRAME_N_PLANES(vf) < 2) return false;
        int uv_h = (h + 1) / 2;
        out_stride = w;
        out_uv_off = w * h;
        out_uv_stride = w;
        need = (size_t)out_uv_off + (size_t)out_uv_stride * (size_t)uv_h;
    } else if (vfmt == GST_VIDEO_FORMAT_YUY2) {
        out_stride = w * 2;
        need = (size_t)out_stride * (size_t)h;
    } else if (vfmt == GST_VIDEO_FORMAT_RGBA) {
        out_stride = w * 4;
        need = (size_t)out_stride * (size_t)h;
    } else {
        return false;
    }

    if (need == 0 || need > 64u * 1024u * 1024u) return false;
    if (*cap_io < need) {
        uint8_t *nb = realloc(*buf_io, need);
        if (!nb) return false;
        *buf_io = nb;
        *cap_io = need;
    }
    uint8_t *dst = *buf_io;

    if (vfmt == GST_VIDEO_FORMAT_NV12) {
        const uint8_t *src_y = (const uint8_t *)GST_VIDEO_FRAME_PLANE_DATA(vf, 0);
        int sy_stride = GST_VIDEO_FRAME_PLANE_STRIDE(vf, 0);
        const uint8_t *src_uv = (const uint8_t *)GST_VIDEO_FRAME_PLANE_DATA(vf, 1);
        int suv_stride = GST_VIDEO_FRAME_PLANE_STRIDE(vf, 1);
        if (!src_y || !src_uv || sy_stride < w || suv_stride < w) return false;

        for (int y = 0; y < h; y++) {
            memcpy(dst + (size_t)y * (size_t)out_stride,
                   src_y + (size_t)y * (size_t)sy_stride, (size_t)w);
        }
        int uv_h = (h + 1) / 2;
        uint8_t *dst_uv = dst + (size_t)out_uv_off;
        for (int y = 0; y < uv_h; y++) {
            memcpy(dst_uv + (size_t)y * (size_t)out_uv_stride,
                   src_uv + (size_t)y * (size_t)suv_stride, (size_t)w);
        }
    } else {
        const uint8_t *src = (const uint8_t *)GST_VIDEO_FRAME_PLANE_DATA(vf, 0);
        int s_stride = GST_VIDEO_FRAME_PLANE_STRIDE(vf, 0);
        if (!src || s_stride < out_stride) return false;
        for (int y = 0; y < h; y++) {
            memcpy(dst + (size_t)y * (size_t)out_stride,
                   src + (size_t)y * (size_t)s_stride, (size_t)out_stride);
        }
    }

    *packed_sz_out = need;
    *stride_out = out_stride;
    *uv_off_out = out_uv_off;
    *uv_stride_out = out_uv_stride;
    return true;
}

static GstFlowReturn on_cam_new_sample(GstAppSink *sink, gpointer user_data) {
    cam_stream_t *cam = user_data;
    if (!cam || cam->stopping) return GST_FLOW_EOS;

    GstSample *sample = gst_app_sink_pull_sample(sink);
    if (!sample) return GST_FLOW_OK;

    GstCaps *caps = gst_sample_get_caps(sample);
    GstBuffer *buf = gst_sample_get_buffer(sample);
    GstVideoInfo vinfo;
    if (caps && buf && gst_video_info_from_caps(&vinfo, caps)) {
        GstVideoFrame vframe;
        if (gst_video_frame_map(&vframe, &vinfo, buf, GST_MAP_READ)) {
            int w = GST_VIDEO_FRAME_WIDTH(&vframe);
            int h = GST_VIDEO_FRAME_HEIGHT(&vframe);
            size_t packed_sz = 0;
            int stride = 0, uv_off = 0, uv_stride = 0;

            if (pack_mapped_video_frame(&vframe, &cam->pack_buf, &cam->pack_buf_cap,
                                        &packed_sz, &stride, &uv_off, &uv_stride)) {
                int64_t ts_ns = GST_BUFFER_PTS_IS_VALID(buf) ? (int64_t)GST_BUFFER_PTS(buf) : 0;
                if (ts_ns <= 0) {
                    struct timespec ts;
                    clock_gettime(CLOCK_BOOTTIME, &ts);
                    ts_ns = (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
                }

                bool do_cap = false;
                char cpath[512] = {0};
                int cqual = 90;
                char cfmt[16] = "RGBA";
                bool emit_ev = false;
                int slot = 0;
                uint64_t seq = 0;
                size_t written = 0;
                uint64_t owner = 0;
                int stream_id = 0;

                pthread_mutex_lock(&cam->lock);
                if (!cam->got_frame) {
                    cam->width = w;
                    cam->height = h;
                    cam->stride = stride;
                    cam->uv_offset = uv_off;
                    cam->uv_stride = uv_stride;
                    cam->slot_size = packed_sz;
                    if (!cam->first_frame && packed_sz > 0 && packed_sz <= 32u * 1024u * 1024u) {
                        cam->first_frame = malloc(packed_sz);
                        if (cam->first_frame) {
                            memcpy(cam->first_frame, cam->pack_buf, packed_sz);
                            cam->first_frame_size = packed_sz;
                        }
                    }
                    cam->got_frame = true;
                }

                if (cam->cap_pending) {
                    do_cap = true;
                    snprintf(cpath, sizeof(cpath), "%s", cam->cap_path);
                    cqual = cam->cap_quality;
                    snprintf(cfmt, sizeof(cfmt), "%s", cam->format);
                    cam->cap_pending = false;
                }

                /* Never truncate a frame into an undersized memfd slot */
                if (cam->streaming && !cam->stopping && cam->memfd_map &&
                    cam->slot_size >= packed_sz && packed_sz > 0) {
                    written = packed_sz;
                    seq = ++cam->frame_seq;
                    slot = (int)(seq % CAM_RING_SLOTS);
                    memcpy(cam->memfd_map + (size_t)slot * cam->slot_size,
                           cam->pack_buf, written);
                    owner = cam->owner_client_id;
                    stream_id = cam->stream_id;
                    emit_ev = true;
                }
                pthread_mutex_unlock(&cam->lock);

                if (do_cap) {
                    bool ok = encode_frame_to_jpeg(cam->pack_buf, packed_sz, cfmt,
                                                   w, h, cqual, cpath);
                    pthread_mutex_lock(&cam->lock);
                    cam->cap_ok = ok;
                    cam->cap_done = true;
                    pthread_cond_signal(&cam->cap_cv);
                    pthread_mutex_unlock(&cam->lock);
                }

                if (emit_ev && owner != 0) {
                    char ev[320];
                    snprintf(ev, sizeof(ev),
                             "{\"event\":\"camera_frame\",\"streamId\":%d,\"slot\":%d,\"seq\":%llu,"
                             "\"width\":%d,\"height\":%d,\"stride\":%d,\"uvOffset\":%d,"
                             "\"uvStride\":%d,\"size\":%zu,\"tsNs\":%lld}",
                             stream_id, slot, (unsigned long long)seq, w, h, stride,
                             uv_off, uv_stride, written, (long long)ts_ns);
                    bridge_send_to_client_id(cam->ctx, owner, ev);
                }
            }
            gst_video_frame_unmap(&vframe);
        }
    }

    gst_sample_unref(sample);
    return GST_FLOW_OK;
}

static bool try_launch_cam_pipeline(cam_stream_t *cam, const char *desc,
                                    const char *pw_target, const char *libcam_target) {
    GError *err = NULL;
    GstElement *pipe = gst_parse_launch(desc, &err);
    if (!pipe) {
        if (err) {
            fprintf(stderr, "[robot-linux-bridge] camera pipeline parse failed: %s\n", err->message);
            g_error_free(err);
        }
        return false;
    }

    GstElement *src = gst_bin_get_by_name(GST_BIN(pipe), "src");
    GstElement *sink = gst_bin_get_by_name(GST_BIN(pipe), "sink");
    if (!src || !sink) {
        if (src) gst_object_unref(src);
        if (sink) gst_object_unref(sink);
        gst_object_unref(pipe);
        return false;
    }

    if (pw_target && pw_target[0]) {
        g_object_set(G_OBJECT(src), "target-object", pw_target, NULL);
    } else if (libcam_target && libcam_target[0]) {
        g_object_set(G_OBJECT(src), "camera-name", libcam_target, NULL);
    }
    gst_object_unref(src);

    cam->pipeline = pipe;
    cam->appsink = sink;
    cam->got_frame = false;
    cam->stopping = false;
    cam->streaming = false;

    GstAppSinkCallbacks cbs = { .new_sample = on_cam_new_sample };
    gst_app_sink_set_callbacks(GST_APP_SINK(sink), &cbs, cam, NULL);

    if (gst_element_set_state(pipe, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        goto fail;
    }

    GstBus *bus = gst_element_get_bus(pipe);
    bool failed = false;
    for (int step = 0; step < 100; step++) {
        if (cam->got_frame) break;
        GstMessage *msg = gst_bus_timed_pop_filtered(
            bus, 50 * GST_MSECOND,
            GST_MESSAGE_ERROR | GST_MESSAGE_EOS);
        if (!msg) continue;
        if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
            GError *gerr = NULL;
            gst_message_parse_error(msg, &gerr, NULL);
            fprintf(stderr, "[robot-linux-bridge] camera stream error: %s\n",
                    gerr ? gerr->message : "unknown");
            if (gerr) g_error_free(gerr);
            gst_message_unref(msg);
            failed = true;
            break;
        }
        if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_EOS) {
            gst_message_unref(msg);
            failed = true;
            break;
        }
        gst_message_unref(msg);
    }
    gst_object_unref(bus);

    if (!failed && cam->got_frame) return true;
    if (!failed && !cam->got_frame) {
        fprintf(stderr, "[robot-linux-bridge] camera stream produced no frames within 5000ms\n");
    }

fail:
    cam->stopping = true;
    GstAppSinkCallbacks empty_cbs = {0};
    gst_app_sink_set_callbacks(GST_APP_SINK(sink), &empty_cbs, NULL, NULL);
    gst_element_set_state(pipe, GST_STATE_NULL);
    gst_element_get_state(pipe, NULL, NULL, 2 * GST_SECOND);
    gst_object_unref(sink);
    gst_object_unref(pipe);
    cam->appsink = NULL;
    cam->pipeline = NULL;
    free(cam->first_frame);
    cam->first_frame = NULL;
    cam->first_frame_size = 0;
    free(cam->pack_buf);
    cam->pack_buf = NULL;
    cam->pack_buf_cap = 0;
    return false;
}

static void teardown_stream_locked(cam_stream_t *cam) {
    if (!cam->active) return;

    pthread_mutex_lock(&cam->lock);
    cam->stopping = true;
    cam->streaming = false;
    cam->cap_pending = false;
    cam->cap_done = true;
    cam->cap_ok = false;
    pthread_cond_broadcast(&cam->cap_cv);
    pthread_mutex_unlock(&cam->lock);

    if (cam->appsink) {
        GstAppSinkCallbacks empty_cbs = {0};
        gst_app_sink_set_callbacks(GST_APP_SINK(cam->appsink), &empty_cbs, NULL, NULL);
    }
    if (cam->pipeline) {
        gst_element_set_state(cam->pipeline, GST_STATE_NULL);
        gst_element_get_state(cam->pipeline, NULL, NULL, 2 * GST_SECOND);
        gst_object_unref(cam->pipeline);
        cam->pipeline = NULL;
    }
    if (cam->appsink) {
        gst_object_unref(cam->appsink);
        cam->appsink = NULL;
    }

    pthread_mutex_lock(&cam->lock);
    if (cam->memfd_map && cam->memfd_total_size > 0) {
        munmap(cam->memfd_map, cam->memfd_total_size);
        cam->memfd_map = NULL;
        cam->memfd_total_size = 0;
    }
    if (cam->memfd >= 0) {
        close(cam->memfd);
        cam->memfd = -1;
    }
    free(cam->first_frame);
    cam->first_frame = NULL;
    cam->first_frame_size = 0;
    free(cam->pack_buf);
    cam->pack_buf = NULL;
    cam->pack_buf_cap = 0;
    cam->active = false;
    cam->owner_client_id = 0;
    cam->stream_id = 0;
    pthread_mutex_unlock(&cam->lock);
}

static size_t calc_min_frame_bytes(const char *fmt, int w, int h, int *stride_out) {
    if (strcmp(fmt, "NV12") == 0) {
        if (stride_out) *stride_out = w;
        return (size_t)w * (size_t)h * 3 / 2;
    }
    if (strcmp(fmt, "YUY2") == 0) {
        if (stride_out) *stride_out = w * 2;
        return (size_t)w * (size_t)h * 2;
    }
    if (stride_out) *stride_out = w * 4;
    return (size_t)w * (size_t)h * 4;
}

/* =========================================================================
 * Lifecycle & Disconnect Hooks
 * ========================================================================= */
bool bridge_camera_init(bridge_ctx_t *ctx) {
    if (!ctx) return false;
    bridge_cam_mgr_t *mgr = calloc(1, sizeof(*mgr));
    if (!mgr) return false;
    pthread_mutex_init(&mgr->lock, NULL);
    mgr->next_stream_id = 1;
    for (int i = 0; i < MAX_CAM_STREAMS; i++) {
        mgr->streams[i].memfd = -1;
        pthread_mutex_init(&mgr->streams[i].lock, NULL);
        pthread_cond_init(&mgr->streams[i].cap_cv, NULL);
    }
    ctx->cam_mgr = mgr;
    return true;
}

void bridge_camera_shutdown(bridge_ctx_t *ctx) {
    if (!ctx || !ctx->cam_mgr) return;
    bridge_cam_mgr_t *mgr = ctx->cam_mgr;
    pthread_mutex_lock(&mgr->lock);
    for (int i = 0; i < MAX_CAM_STREAMS; i++) {
        if (mgr->streams[i].active) teardown_stream_locked(&mgr->streams[i]);
    }
    pthread_mutex_unlock(&mgr->lock);

    for (int i = 0; i < MAX_CAM_STREAMS; i++) {
        pthread_cond_destroy(&mgr->streams[i].cap_cv);
        pthread_mutex_destroy(&mgr->streams[i].lock);
    }
    pthread_mutex_destroy(&mgr->lock);
    free(mgr);
    ctx->cam_mgr = NULL;
}

void bridge_camera_on_client_disconnect(bridge_ctx_t *ctx, uint64_t client_id) {
    if (!ctx || !ctx->cam_mgr || client_id == 0) return;
    bridge_cam_mgr_t *mgr = ctx->cam_mgr;
    pthread_mutex_lock(&mgr->lock);
    for (int i = 0; i < MAX_CAM_STREAMS; i++) {
        if (mgr->streams[i].active && mgr->streams[i].owner_client_id == client_id) {
            teardown_stream_locked(&mgr->streams[i]);
        }
    }
    pthread_mutex_unlock(&mgr->lock);
}

/* =========================================================================
 * camera.sock Command Dispatcher
 * ========================================================================= */
void bridge_camera_handle(bridge_ctx_t *ctx, bridge_client_t *c, int64_t id,
                          const char *cmd, const char *req_json) {
    bridge_cam_mgr_t *mgr = ctx->cam_mgr;

    if (strcmp(cmd, "ping") == 0) {
        bridge_client_send_ok(c, id, "\"pong\":true,\"version\":\"" BRIDGE_VERSION "\"");
        return;
    }

    if (strcmp(cmd, "flashlight_set") == 0) {
        bool en = false;
        double intensity = 0.8;
        if (!json_get_bool(req_json, "enabled", &en)) {
            bridge_client_send_err(c, id, "missing enabled");
            return;
        }
        json_get_double(req_json, "intensity", &intensity);
        if (bridge_sys_flashlight_set(en, (float)intensity)) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "failed to toggle flashlight");
        return;
    }

    if (strcmp(cmd, "camera_list") == 0) {
        pw_cam_info_t cams[MAX_PW_CAMERAS];
        int n = pw_list_cameras(cams, MAX_PW_CAMERAS);
        bridge_fold_state_t fs;
        bridge_fold_get_snapshot(ctx, &fs);
        sbuf_t sb;
        sbuf_init(&sb, 1024);
        sbuf_printf(&sb, "\"folded\":%s,\"foldKnown\":%s,\"cameras\":[",
                    fs.folded ? "true" : "false",
                    fs.known ? "true" : "false");
        for (int i = 0; i < n; i++) {
            if (i > 0) sbuf_append_char(&sb, ',');
            sbuf_printf(&sb, "{\"index\":%d,\"id\":", i);
            sbuf_append_json_str(&sb, cams[i].id);
            sbuf_printf(&sb, ",\"role\":\"%s\",\"facing\":\"%s\",\"rotation\":%d,\"name\":",
                        camera_role_name(&cams[i]), cams[i].facing, cams[i].rotation);
            sbuf_append_json_str(&sb, cams[i].name);
            sbuf_append(&sb, ",\"sensor\":");
            sbuf_append_json_str(&sb, cams[i].sensor);
            sbuf_append_char(&sb, '}');
        }
        sbuf_append_char(&sb, ']');
        bridge_client_send_ok(c, id, sb.data);
        sbuf_free(&sb);
        return;
    }

    if (strcmp(cmd, "camera_start") == 0) {
        if (!mgr || !ensure_gst(mgr)) {
            bridge_client_send_err(c, id, "gstreamer unavailable");
            return;
        }
        char cam_id[256] = {0};
        char fmt[16] = "RGBA";
        int req_w = 1280, req_h = 720, req_fps = 30;
        json_get_string(req_json, "cameraId", cam_id, sizeof(cam_id));
        json_get_string(req_json, "format", fmt, sizeof(fmt));
        json_get_int(req_json, "width", &req_w);
        json_get_int(req_json, "height", &req_h);
        json_get_int(req_json, "fps", &req_fps);
        (void)req_fps;

        if (req_w < 64 || req_w > 4096) req_w = 1280;
        if (req_h < 64 || req_h > 4096) req_h = 720;
        if (strcmp(fmt, "RGBA") != 0 && strcmp(fmt, "NV12") != 0 && strcmp(fmt, "YUY2") != 0) {
            snprintf(fmt, sizeof(fmt), "RGBA");
        }

        /* Resolve cameraId against PipeWire nodes FIRST (never open /dev/media0 directly!) */
        bool use_pipewire = false;
        char pw_target[256] = {0};
        if (strncmp(cam_id, "libcamera_input.", 16) == 0 || strncmp(cam_id, "v4l2_input.", 11) == 0) {
            use_pipewire = true;
            snprintf(pw_target, sizeof(pw_target), "%s", cam_id);
        } else {
            pw_cam_info_t cams[MAX_PW_CAMERAS];
            int n = pw_list_cameras(cams, MAX_PW_CAMERAS);
            if (n > 0) {
                use_pipewire = true;
                if (!cam_id[0]) {
                    snprintf(pw_target, sizeof(pw_target), "%s", cams[0].id);
                } else {
                    bool matched = false;
                    for (int i = 0; i < n; i++) {
                        if (strcmp(cam_id, cams[i].id) == 0 ||
                            (cams[i].libcamera_path[0] && strcmp(cam_id, cams[i].libcamera_path) == 0)) {
                            snprintf(pw_target, sizeof(pw_target), "%s", cams[i].id);
                            matched = true;
                            break;
                        }
                    }
                    if (!matched) {
                        char *end = NULL;
                        long idx = strtol(cam_id, &end, 10);
                        if (end && *end == '\0' && idx >= 0 && idx < n) {
                            snprintf(pw_target, sizeof(pw_target), "%s", cams[idx].id);
                        } else {
                            snprintf(pw_target, sizeof(pw_target), "%s", cams[0].id);
                        }
                    }
                }
            }
        }

        pthread_mutex_lock(&mgr->lock);
        cam_stream_t *slot = NULL;
        for (int i = 0; i < MAX_CAM_STREAMS; i++) {
            if (!mgr->streams[i].active) { slot = &mgr->streams[i]; break; }
        }
        if (!slot) {
            pthread_mutex_unlock(&mgr->lock);
            bridge_client_send_err(c, id, "max concurrent camera streams reached");
            return;
        }

        slot->active = true;
        slot->stream_id = mgr->next_stream_id++;
        slot->owner_client_id = c->client_id;
        slot->ctx = ctx;
        slot->width = req_w;
        slot->height = req_h;
        slot->uv_offset = 0;
        slot->uv_stride = 0;
        slot->slot_size = calc_min_frame_bytes(fmt, req_w, req_h, &slot->stride);
        snprintf(slot->format, sizeof(slot->format), "%s", fmt);
        slot->frame_seq = 0;
        slot->memfd = -1;
        slot->memfd_map = NULL;
        slot->memfd_total_size = 0;
        slot->first_frame = NULL;
        slot->first_frame_size = 0;
        slot->pack_buf = NULL;
        slot->pack_buf_cap = 0;

        char desc[512];
        bool ok = false;
        if (use_pipewire) {
            snprintf(desc, sizeof(desc),
                     "pipewiresrc name=src do-timestamp=true ! "
                     "videoconvert ! videoscale ! video/x-raw,format=%s,width=%d,height=%d ! "
                     "appsink name=sink max-buffers=2 drop=true sync=false",
                     fmt, req_w, req_h);
            ok = try_launch_cam_pipeline(slot, desc, pw_target, NULL);
            if (!ok) {
                snprintf(desc, sizeof(desc),
                         "pipewiresrc name=src do-timestamp=true ! "
                         "videoconvert ! video/x-raw,format=%s ! "
                         "appsink name=sink max-buffers=2 drop=true sync=false",
                         fmt);
                ok = try_launch_cam_pipeline(slot, desc, pw_target, NULL);
            }
        } else {
            snprintf(desc, sizeof(desc),
                     "libcamerasrc name=src ! "
                     "videoconvert ! videoscale ! video/x-raw,format=%s,width=%d,height=%d ! "
                     "appsink name=sink max-buffers=2 drop=true sync=false",
                     fmt, req_w, req_h);
            ok = try_launch_cam_pipeline(slot, desc, NULL, cam_id);
            if (!ok) {
                snprintf(desc, sizeof(desc),
                         "libcamerasrc name=src ! videoconvert ! video/x-raw,format=%s ! "
                         "appsink name=sink max-buffers=2 drop=true sync=false",
                         fmt);
                ok = try_launch_cam_pipeline(slot, desc, NULL, cam_id);
            }
        }

        if (!ok) {
            teardown_stream_locked(slot);
            pthread_mutex_unlock(&mgr->lock);
            bridge_client_send_err(c, id, "camera stream failed to start");
            return;
        }

        /* Allocate 2-slot memfd sized from negotiated frame dimensions */
        pthread_mutex_lock(&slot->lock);
        int neg_w = slot->width > 0 ? slot->width : req_w;
        int neg_h = slot->height > 0 ? slot->height : req_h;
        int min_stride = 0;
        size_t min_bytes = calc_min_frame_bytes(slot->format, neg_w, neg_h, &min_stride);
        size_t s_size = slot->slot_size >= min_bytes ? slot->slot_size : min_bytes;
        int neg_stride = slot->stride > 0 ? slot->stride : min_stride;
        slot->slot_size = s_size;
        slot->stride = neg_stride;

        size_t total_sz = s_size * CAM_RING_SLOTS;
        int mfd = memfd_create("robot-bridge-cam", MFD_CLOEXEC);
        if (mfd < 0 || ftruncate(mfd, (off_t)total_sz) < 0) {
            if (mfd >= 0) close(mfd);
            pthread_mutex_unlock(&slot->lock);
            teardown_stream_locked(slot);
            pthread_mutex_unlock(&mgr->lock);
            bridge_client_send_err(c, id, "memfd allocation failed");
            return;
        }
        uint8_t *mapped = mmap(NULL, total_sz, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
        if (mapped == MAP_FAILED) {
            close(mfd);
            pthread_mutex_unlock(&slot->lock);
            teardown_stream_locked(slot);
            pthread_mutex_unlock(&mgr->lock);
            bridge_client_send_err(c, id, "memfd mmap failed");
            return;
        }
        slot->memfd = mfd;
        slot->memfd_map = mapped;
        slot->memfd_total_size = total_sz;
        bool has_initial = false;
        if (slot->first_frame && slot->first_frame_size > 0 && slot->first_frame_size <= s_size) {
            memcpy(mapped, slot->first_frame, slot->first_frame_size);
            has_initial = true;
        }
        free(slot->first_frame);
        slot->first_frame = NULL;
        slot->first_frame_size = 0;
        int sid = slot->stream_id;
        int neg_uv_off = slot->uv_offset;
        int neg_uv_stride = slot->uv_stride;
        char neg_fmt[16];
        snprintf(neg_fmt, sizeof(neg_fmt), "%s", slot->format);
        pthread_mutex_unlock(&slot->lock);

        char reply[384];
        snprintf(reply, sizeof(reply),
                 "{\"id\":%lld,\"ok\":true,\"streamId\":%d,\"width\":%d,\"height\":%d,"
                 "\"stride\":%d,\"uvOffset\":%d,\"uvStride\":%d,\"format\":\"%s\","
                 "\"slotSize\":%zu,\"slots\":%d,\"hasInitialFrame\":%s}",
                 (long long)id, sid, neg_w, neg_h, neg_stride, neg_uv_off, neg_uv_stride,
                 neg_fmt, s_size, CAM_RING_SLOTS, has_initial ? "true" : "false");
        bool sent = bridge_client_send_line_fd(c, reply, mfd);
        if (sent) {
            pthread_mutex_lock(&slot->lock);
            if (!slot->stopping) {
                slot->streaming = true;
            }
            pthread_mutex_unlock(&slot->lock);
        } else {
            teardown_stream_locked(slot);
        }
        pthread_mutex_unlock(&mgr->lock);
        return;
    }

    if (strcmp(cmd, "camera_capture_jpeg") == 0) {
        if (!mgr) { bridge_client_send_err(c, id, "camera mgr unavailable"); return; }
        int sid = 0, qual = 90;
        char path[512] = {0};
        json_get_int(req_json, "streamId", &sid);
        json_get_int(req_json, "quality", &qual);
        if (!json_get_string(req_json, "outputPath", path, sizeof(path)) || !path[0]) {
            bridge_client_send_err(c, id, "missing outputPath");
            return;
        }
        if (qual < 10 || qual > 100) qual = 90;

        pthread_mutex_lock(&mgr->lock);
        cam_stream_t *cam = NULL;
        for (int i = 0; i < MAX_CAM_STREAMS; i++) {
            if (mgr->streams[i].active && mgr->streams[i].owner_client_id == c->client_id &&
                (sid == 0 || mgr->streams[i].stream_id == sid)) {
                cam = &mgr->streams[i];
                break;
            }
        }
        if (!cam) {
            pthread_mutex_unlock(&mgr->lock);
            bridge_client_send_err(c, id, "stream not found");
            return;
        }

        pthread_mutex_lock(&cam->lock);
        snprintf(cam->cap_path, sizeof(cam->cap_path), "%s", path);
        cam->cap_quality = qual;
        cam->cap_done = false;
        cam->cap_ok = false;
        cam->cap_pending = true;
        pthread_mutex_unlock(&mgr->lock);

        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 5;
        while (!cam->cap_done) {
            if (pthread_cond_timedwait(&cam->cap_cv, &cam->lock, &ts) != 0) break;
        }
        bool ok = cam->cap_done && cam->cap_ok;
        cam->cap_pending = false;
        pthread_mutex_unlock(&cam->lock);

        if (ok) {
            sbuf_t sb;
            sbuf_init(&sb, 256);
            sbuf_append(&sb, "\"path\":");
            sbuf_append_json_str(&sb, path);
            bridge_client_send_ok(c, id, sb.data);
            sbuf_free(&sb);
        } else {
            bridge_client_send_err(c, id, "jpeg capture failed");
        }
        return;
    }

    if (strcmp(cmd, "camera_stop") == 0) {
        if (!mgr) { bridge_client_send_ok(c, id, NULL); return; }
        int sid = 0;
        json_get_int(req_json, "streamId", &sid);
        pthread_mutex_lock(&mgr->lock);
        for (int i = 0; i < MAX_CAM_STREAMS; i++) {
            if (mgr->streams[i].active && mgr->streams[i].owner_client_id == c->client_id &&
                (sid == 0 || mgr->streams[i].stream_id == sid)) {
                teardown_stream_locked(&mgr->streams[i]);
            }
        }
        pthread_mutex_unlock(&mgr->lock);
        bridge_client_send_ok(c, id, NULL);
        return;
    }

    bridge_client_send_err(c, id, "unknown camera command");
}
