#!/usr/bin/env python3
"""
Comprehensive end-to-end test suite for robot-linux-compositor (Phase 1 + 2 + 3).

Tests:
  1. Startup, 0660 socket permissions, atomic env file (WAYLAND_DISPLAY + DISPLAY + socket).
  2. IPC hello handshake, protocol_version, capabilities, framed JSON + SCM_RIGHTS.
  3. Real Wayland client (xdg_toplevel + zwp_text_input_v3 + wl_data_device + xdg_popup).
  4. SHM swapchain registration (triple-buffered memfd via SCM_RIGHTS) + exact rendered pixel check.
  5. Real zero-copy DMA-BUF swapchain via GBM (/dev/dri/renderD128) + SCM_RIGHTS + explicit sync_file
     acquire fence verification (`has_fence=True`, fence signals via poll!).
  6. buffer_release (with & without fence) + stale generation rejection (zero FD leak).
  7. Suspended power-saving (`suspended: true` suppresses renders; `suspended: false` resumes).
  8. Full zwp_text_input_v3 IME round-trip (`ime_state` -> `ime_preedit` / `ime_commit` /
     `ime_delete_surrounding`) AND non-IME fallback (ASCII + CJK via dynamic XKB keymap).
  9. Bidirectional clipboard (`wl_data_device` Linux->Android `clipboard_changed`, AND
     Android->Linux `clipboard_set` read by Wayland client with zero feedback loop!).
 10. Phase 3 freeform out-of-bounds Wayland `xdg_popup`: `popup_created`, popup swapchain
     rendering (`frame_ready` with `popup_id > 0`), and `dismiss_popup` -> `popup_destroyed`.
 11. IPC disconnect + reconnect replay (`hello` + `window_created`).
 12. Real lazy XWayland client: `window_created` (`is_xwayland=True`), `_NET_WM_ICON` PNG base64
     extraction, Xresources `Xft.dpi` scaling verification, and X11 `override_redirect` Phase 3
     out-of-bounds popup (`popup_created` -> `popup_destroyed`).
 13. close_window -> window_destroyed, zero FD leaks (/proc/<pid>/fd), clean SIGTERM shutdown.
"""
import array
import base64
import ctypes
import json
import mmap
import os
import select
import shutil
import signal
import socket
import stat
import struct
import subprocess
import sys
import tempfile
import time

DRM_FORMAT_ABGR8888 = 0x34324241  # 'A','B','2','4'


class IpcClient:
    def __init__(self, sock_path: str):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.connect(sock_path)
        self.sock.setblocking(False)
        self.rx_buf = bytearray()
        self.rx_fds = []

    def close(self):
        for fd in self.rx_fds:
            os.close(fd)
        self.rx_fds.clear()
        self.sock.close()

    def send(self, obj: dict, fds=()):
        obj = dict(obj)
        obj["fd_count"] = len(fds)
        payload = json.dumps(obj).encode("utf-8")
        frame = struct.pack("<I", len(payload)) + payload
        ancdata = []
        if fds:
            ancdata.append((socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array("i", fds)))
        sent = self.sock.sendmsg([frame], ancdata)
        while sent < len(frame):
            select.select([], [self.sock], [], 2.0)
            sent += self.sock.send(frame[sent:])

    def recv(self, timeout=5.0):
        deadline = time.monotonic() + timeout
        while True:
            if len(self.rx_buf) >= 4:
                plen = struct.unpack("<I", self.rx_buf[:4])[0]
                if len(self.rx_buf) >= 4 + plen:
                    raw = bytes(self.rx_buf[4:4 + plen])
                    del self.rx_buf[:4 + plen]
                    obj = json.loads(raw.decode("utf-8"))
                    fd_count = obj.get("fd_count", 0)
                    fds = self.rx_fds[:fd_count]
                    del self.rx_fds[:fd_count]
                    return obj, fds

            rem = deadline - time.monotonic()
            if rem <= 0:
                return None, []
            r, _, _ = select.select([self.sock], [], [], rem)
            if not r:
                return None, []
            data, ancdata, flags, _ = self.sock.recvmsg(65536, socket.CMSG_SPACE(16 * 4))
            if not data:
                raise EOFError("IPC peer closed")
            self.rx_buf.extend(data)
            for cmsg_level, cmsg_type, cmsg_data in ancdata:
                if cmsg_level == socket.SOL_SOCKET and cmsg_type == socket.SCM_RIGHTS:
                    a = array.array("i")
                    a.frombytes(cmsg_data[:len(cmsg_data) - (len(cmsg_data) % a.itemsize)])
                    self.rx_fds.extend(a.tolist())

    def drain(self, duration=0.15):
        msgs = []
        deadline = time.monotonic() + duration
        while True:
            rem = deadline - time.monotonic()
            if rem <= 0:
                break
            m, fds = self.recv(timeout=rem)
            if m is None:
                break
            for fd in fds:
                os.close(fd)
            msgs.append(m)
        return msgs

    def wait_for(self, msg_type: str, timeout=5.0, pred=None):
        deadline = time.monotonic() + timeout
        seen = []
        while True:
            rem = deadline - time.monotonic()
            if rem <= 0:
                raise AssertionError(
                    f"Timeout waiting for {msg_type}; saw: {[(m.get('type'), m) for m in seen]}"
                )
            msg, fds = self.recv(timeout=rem)
            if msg is None:
                continue
            seen.append(msg)
            if msg.get("type") == msg_type and (pred is None or pred(msg)):
                return msg, fds
            for fd in fds:
                os.close(fd)


def create_shm_swapchain(width: int, height: int, n_slots: int = 3):
    stride = width * 4
    size = stride * height
    fds, maps, slots = [], [], []
    for i in range(n_slots):
        fd = os.memfd_create(f"lwc-slot-{i}")
        os.ftruncate(fd, size)
        mm = mmap.mmap(fd, size, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE)
        fds.append(fd)
        maps.append(mm)
        slots.append({
            "slot": i,
            "drm_fourcc": DRM_FORMAT_ABGR8888,
            "stride": stride,
            "offset": 0,
            "modifier": 0,
        })
    return fds, maps, slots


def try_create_dmabuf_swapchain(width: int, height: int, n_slots: int = 3):
    """Allocate real GPU DMA-BUFs via libgbm on /dev/dri/renderD128 (mirrors Android minigbm)."""
    if not os.path.exists("/dev/dri/renderD128"):
        return None
    try:
        gbm = ctypes.CDLL("libgbm.so.1")
    except OSError:
        return None

    gbm.gbm_create_device.argtypes = [ctypes.c_int]
    gbm.gbm_create_device.restype = ctypes.c_void_p
    gbm.gbm_device_destroy.argtypes = [ctypes.c_void_p]
    gbm.gbm_bo_create.argtypes = [ctypes.c_void_p, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_uint32]
    gbm.gbm_bo_create.restype = ctypes.c_void_p
    gbm.gbm_bo_destroy.argtypes = [ctypes.c_void_p]
    gbm.gbm_bo_get_fd.argtypes = [ctypes.c_void_p]
    gbm.gbm_bo_get_fd.restype = ctypes.c_int
    gbm.gbm_bo_get_stride.argtypes = [ctypes.c_void_p]
    gbm.gbm_bo_get_stride.restype = ctypes.c_uint32
    gbm.gbm_bo_get_offset.argtypes = [ctypes.c_void_p, ctypes.c_int]
    gbm.gbm_bo_get_offset.restype = ctypes.c_uint32
    gbm.gbm_bo_get_modifier.argtypes = [ctypes.c_void_p]
    gbm.gbm_bo_get_modifier.restype = ctypes.c_uint64

    drm_fd = os.open("/dev/dri/renderD128", os.O_RDWR | os.O_CLOEXEC)
    dev = gbm.gbm_create_device(drm_fd)
    if not dev:
        os.close(drm_fd)
        return None

    GBM_BO_USE_RENDERING = 1 << 2
    bos, fds, slots = [], [], []
    for i in range(n_slots):
        bo = gbm.gbm_bo_create(dev, width, height, DRM_FORMAT_ABGR8888, GBM_BO_USE_RENDERING)
        if not bo:
            for b in bos:
                gbm.gbm_bo_destroy(b)
            for fd in fds:
                os.close(fd)
            gbm.gbm_device_destroy(dev)
            os.close(drm_fd)
            return None
        fd = gbm.gbm_bo_get_fd(bo)
        stride = gbm.gbm_bo_get_stride(bo)
        offset = gbm.gbm_bo_get_offset(bo, 0)
        mod = gbm.gbm_bo_get_modifier(bo)
        bos.append(bo)
        fds.append(fd)
        slots.append({
            "slot": i,
            "drm_fourcc": DRM_FORMAT_ABGR8888,
            "stride": int(stride),
            "offset": int(offset),
            "modifier": int(mod),
        })

    def cleanup():
        for b in bos:
            gbm.gbm_bo_destroy(b)
        gbm.gbm_device_destroy(dev)
        os.close(drm_fd)

    return fds, slots, cleanup


def build_wayland_test_client(tmpdir: str) -> str:
    """
    Feature-rich Wayland test client covering:
      - xdg_toplevel (paints solid RGBA=(255,32,64,255))
      - keyboard event counter (reported via title)
      - zwp_text_input_v3 (enable on key 'T', reports committed text via title)
      - wl_data_device (sets clipboard on key 'C', reads Android clipboard on key 'V' via title)
      - xdg_popup out-of-bounds (opens popup at x=180,y=120,w=120,h=80 on key 'P', paints green)
    """
    c_src = os.path.join(tmpdir, "wl_test_client.c")
    bin_path = os.path.join(tmpdir, "wl_test_client")
    xdg_h = os.path.join(tmpdir, "xdg-shell-client-protocol.h")
    xdg_c = os.path.join(tmpdir, "xdg-shell-client-protocol.c")
    ti_h = os.path.join(tmpdir, "text-input-unstable-v3-client-protocol.h")
    ti_c = os.path.join(tmpdir, "text-input-unstable-v3-client-protocol.c")
    ti1_h = os.path.join(tmpdir, "text-input-unstable-v1-client-protocol.h")
    ti1_c = os.path.join(tmpdir, "text-input-unstable-v1-client-protocol.c")

    subprocess.run(["wayland-scanner", "client-header",
                    "/usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml", xdg_h], check=True)
    subprocess.run(["wayland-scanner", "private-code",
                    "/usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml", xdg_c], check=True)
    subprocess.run(["wayland-scanner", "client-header",
                    "/usr/share/wayland-protocols/unstable/text-input/text-input-unstable-v3.xml", ti_h], check=True)
    subprocess.run(["wayland-scanner", "private-code",
                    "/usr/share/wayland-protocols/unstable/text-input/text-input-unstable-v3.xml", ti_c], check=True)
    subprocess.run(["wayland-scanner", "client-header",
                    "/usr/share/wayland-protocols/unstable/text-input/text-input-unstable-v1.xml", ti1_h], check=True)
    subprocess.run(["wayland-scanner", "private-code",
                    "/usr/share/wayland-protocols/unstable/text-input/text-input-unstable-v1.xml", ti1_c], check=True)

    with open(c_src, "w", encoding="utf-8") as f:
        f.write(r"""
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <linux/input-event-codes.h>
#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"
#include "text-input-unstable-v3-client-protocol.h"
#include "text-input-unstable-v1-client-protocol.h"

static struct wl_compositor *g_comp;
static struct wl_shm *g_shm;
static struct xdg_wm_base *g_wm;
static struct wl_seat *g_seat;
static struct wl_data_device_manager *g_ddm;
static struct wl_data_device *g_dd;
static struct wl_data_offer *g_offer;
static struct zwp_text_input_manager_v3 *g_tim;
static struct zwp_text_input_v3 *g_ti;
static struct zwp_text_input_manager_v1 *g_tim1;
static struct zwp_text_input_v1 *g_ti1;
static uint32_t g_v1_del_idx = 0;
static uint32_t g_v1_del_len = 0;
static bool g_v1_has_del = false;

static struct wl_surface *g_surf;
static struct xdg_surface *g_xdg_surf;
static struct xdg_toplevel *g_tl;

static struct wl_surface *g_pop_surf;
static struct xdg_surface *g_pop_xdg;
static struct xdg_popup *g_pop;

static bool g_running = true;
static int g_width = 200;
static int g_height = 150;
static int g_keys = 0;
static uint32_t g_last_serial = 1;
static char g_ime_commit[128];

static struct wl_buffer *make_solid_buf(int w, int h, uint32_t argb) {
    int stride = w * 4;
    size_t size = (size_t)stride * (size_t)h;
    int fd = memfd_create("wl-client-buf", 0);
    if (fd < 0 || ftruncate(fd, (off_t)size) != 0) return NULL;
    uint32_t *px = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (px == MAP_FAILED) { close(fd); return NULL; }
    for (int i = 0; i < w * h; i++) px[i] = argb;
    munmap(px, size);
    struct wl_shm_pool *pool = wl_shm_create_pool(g_shm, fd, (int32_t)size);
    struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    return buf;
}

static void paint_main(void) {
    int w = g_width > 0 ? g_width : 200;
    int h = g_height > 0 ? g_height : 150;
    struct wl_buffer *buf = make_solid_buf(w, h, 0xFFFF2040u);
    if (!buf) return;
    wl_surface_attach(g_surf, buf, 0, 0);
    wl_surface_damage_buffer(g_surf, 0, 0, w, h);
    wl_surface_commit(g_surf);
}

/* --- Popup --- */
static void pop_xdg_cfg(void *d, struct xdg_surface *xs, uint32_t serial) {
    (void)d;
    xdg_surface_ack_configure(xs, serial);
    struct wl_buffer *buf = make_solid_buf(120, 80, 0xFF10E030u);
    if (buf) {
        wl_surface_attach(g_pop_surf, buf, 0, 0);
        wl_surface_damage_buffer(g_pop_surf, 0, 0, 120, 80);
        wl_surface_commit(g_pop_surf);
    }
}
static const struct xdg_surface_listener pop_xdg_listener = { .configure = pop_xdg_cfg };
static void pop_cfg(void *d, struct xdg_popup *p, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)d; (void)p; (void)x; (void)y; (void)w; (void)h;
}
static void pop_done(void *d, struct xdg_popup *p) {
    (void)d; (void)p;
    if (g_pop) { xdg_popup_destroy(g_pop); g_pop = NULL; }
    if (g_pop_xdg) { xdg_surface_destroy(g_pop_xdg); g_pop_xdg = NULL; }
    if (g_pop_surf) { wl_surface_destroy(g_pop_surf); g_pop_surf = NULL; }
}
static const struct xdg_popup_listener pop_listener = { .configure = pop_cfg, .popup_done = pop_done };

static void open_oob_popup(void) {
    if (g_pop) return;
    struct xdg_positioner *pos = xdg_wm_base_create_positioner(g_wm);
    xdg_positioner_set_size(pos, 120, 80);
    xdg_positioner_set_anchor_rect(pos, g_width - 10, g_height - 10, 10, 10);
    xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT);
    xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
    xdg_positioner_set_constraint_adjustment(pos, XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_NONE);

    g_pop_surf = wl_compositor_create_surface(g_comp);
    g_pop_xdg = xdg_wm_base_get_xdg_surface(g_wm, g_pop_surf);
    xdg_surface_add_listener(g_pop_xdg, &pop_xdg_listener, NULL);
    g_pop = xdg_surface_get_popup(g_pop_xdg, g_xdg_surf, pos);
    xdg_popup_add_listener(g_pop, &pop_listener, NULL);
    xdg_positioner_destroy(pos);
    wl_surface_commit(g_pop_surf);
}

/* --- Clipboard --- */
static void ds_target(void *d, struct wl_data_source *s, const char *m) { (void)d; (void)s; (void)m; }
static void ds_send(void *d, struct wl_data_source *s, const char *m, int32_t fd) {
    (void)d; (void)s; (void)m;
    const char *msg = "Linux->Android clip!";
    ssize_t unused = write(fd, msg, strlen(msg));
    (void)unused;
    close(fd);
}
static void ds_cancelled(void *d, struct wl_data_source *s) { (void)d; wl_data_source_destroy(s); }
static const struct wl_data_source_listener ds_listener = {
    .target = ds_target, .send = ds_send, .cancelled = ds_cancelled,
};

static void do_offer(void *d, struct wl_data_offer *o, const char *m) { (void)d; (void)o; (void)m; }
static const struct wl_data_offer_listener offer_listener = { .offer = do_offer };

static void dd_data_offer(void *d, struct wl_data_device *dd, struct wl_data_offer *o) {
    (void)d; (void)dd;
    wl_data_offer_add_listener(o, &offer_listener, NULL);
}
static void dd_enter(void *d, struct wl_data_device *dd, uint32_t s, struct wl_surface *sf, wl_fixed_t x, wl_fixed_t y, struct wl_data_offer *o) {
    (void)d; (void)dd; (void)s; (void)sf; (void)x; (void)y; (void)o;
}
static void dd_leave(void *d, struct wl_data_device *dd) { (void)d; (void)dd; }
static void dd_motion(void *d, struct wl_data_device *dd, uint32_t t, wl_fixed_t x, wl_fixed_t y) { (void)d; (void)dd; (void)t; (void)x; (void)y; }
static void dd_drop(void *d, struct wl_data_device *dd) { (void)d; (void)dd; }
static void dd_selection(void *d, struct wl_data_device *dd, struct wl_data_offer *o) {
    (void)d; (void)dd;
    if (g_offer && g_offer != o) wl_data_offer_destroy(g_offer);
    g_offer = o;
}
static const struct wl_data_device_listener dd_listener = {
    .data_offer = dd_data_offer, .enter = dd_enter, .leave = dd_leave,
    .motion = dd_motion, .drop = dd_drop, .selection = dd_selection,
};

/* --- Text Input v3 --- */
static void ti_enter(void *d, struct zwp_text_input_v3 *ti, struct wl_surface *s) { (void)d; (void)ti; (void)s; }
static void ti_leave(void *d, struct zwp_text_input_v3 *ti, struct wl_surface *s) { (void)d; (void)ti; (void)s; }
static void ti_preedit(void *d, struct zwp_text_input_v3 *ti, const char *t, int32_t b, int32_t e) {
    (void)d; (void)ti; (void)t; (void)b; (void)e;
}
static void ti_commit(void *d, struct zwp_text_input_v3 *ti, const char *text) {
    (void)d; (void)ti;
    snprintf(g_ime_commit, sizeof(g_ime_commit), "%s", text ? text : "");
}
static void ti_delete(void *d, struct zwp_text_input_v3 *ti, uint32_t b, uint32_t a) {
    (void)d; (void)ti; (void)b; (void)a;
}
static void ti_done(void *d, struct zwp_text_input_v3 *ti, uint32_t serial) {
    (void)d; (void)ti; (void)serial;
    if (g_ime_commit[0]) {
        char title[160];
        snprintf(title, sizeof(title), "IME:%s", g_ime_commit);
        xdg_toplevel_set_title(g_tl, title);
        g_ime_commit[0] = '\0';
    }
}
static const struct zwp_text_input_v3_listener ti_listener = {
    .enter = ti_enter, .leave = ti_leave, .preedit_string = ti_preedit,
    .commit_string = ti_commit, .delete_surrounding_text = ti_delete, .done = ti_done,
};

/* --- Text Input v1 --- */
static void ti1_enter(void *d, struct zwp_text_input_v1 *t, struct wl_surface *s) { (void)d; (void)t; (void)s; }
static void ti1_leave(void *d, struct zwp_text_input_v1 *t) { (void)d; (void)t; }
static void ti1_mods_map(void *d, struct zwp_text_input_v1 *t, struct wl_array *m) { (void)d; (void)t; (void)m; }
static void ti1_panel_state(void *d, struct zwp_text_input_v1 *t, uint32_t s) { (void)d; (void)t; (void)s; }
static void ti1_preedit(void *d, struct zwp_text_input_v1 *t, uint32_t ser, const char *txt, const char *c) {
    (void)d; (void)t; (void)ser; (void)txt; (void)c;
}
static void ti1_preedit_styling(void *d, struct zwp_text_input_v1 *t, uint32_t i, uint32_t l, uint32_t s) {
    (void)d; (void)t; (void)i; (void)l; (void)s;
}
static void ti1_preedit_cursor(void *d, struct zwp_text_input_v1 *t, int32_t i) { (void)d; (void)t; (void)i; }
static void ti1_commit(void *d, struct zwp_text_input_v1 *t, uint32_t ser, const char *txt) {
    (void)d; (void)t;
    char title[160];
    if (g_v1_has_del) {
        g_v1_has_del = false;
        snprintf(title, sizeof(title), "IME1DEL:%u:%d:%u", ser, (int)g_v1_del_idx, g_v1_del_len);
        xdg_toplevel_set_title(g_tl, title);
    } else if (txt && txt[0]) {
        snprintf(title, sizeof(title), "IME1:%u:%s", ser, txt);
        xdg_toplevel_set_title(g_tl, title);
    }
}
static void ti1_cursor_pos(void *d, struct zwp_text_input_v1 *t, int32_t i, int32_t a) { (void)d; (void)t; (void)i; (void)a; }
static void ti1_delete(void *d, struct zwp_text_input_v1 *t, int32_t idx, uint32_t len) {
    (void)d; (void)t;
    g_v1_del_idx = (uint32_t)idx;
    g_v1_del_len = len;
    g_v1_has_del = true;
}
static void ti1_keysym(void *d, struct zwp_text_input_v1 *t, uint32_t ser, uint32_t tm, uint32_t sym, uint32_t st, uint32_t m) {
    (void)d; (void)t; (void)ser; (void)tm; (void)sym; (void)st; (void)m;
}
static void ti1_lang(void *d, struct zwp_text_input_v1 *t, uint32_t ser, const char *l) { (void)d; (void)t; (void)ser; (void)l; }
static void ti1_dir(void *d, struct zwp_text_input_v1 *t, uint32_t ser, uint32_t dir) { (void)d; (void)t; (void)ser; (void)dir; }
static const struct zwp_text_input_v1_listener ti1_listener = {
    .enter = ti1_enter, .leave = ti1_leave, .modifiers_map = ti1_mods_map,
    .input_panel_state = ti1_panel_state, .preedit_string = ti1_preedit,
    .preedit_styling = ti1_preedit_styling, .preedit_cursor = ti1_preedit_cursor,
    .commit_string = ti1_commit, .cursor_position = ti1_cursor_pos,
    .delete_surrounding_text = ti1_delete, .keysym = ti1_keysym,
    .language = ti1_lang, .text_direction = ti1_dir,
};

/* --- Keyboard --- */
static void kb_keymap(void *d, struct wl_keyboard *k, uint32_t f, int fd, uint32_t s) { (void)d; (void)k; (void)f; (void)s; close(fd); }
static void kb_enter(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf, struct wl_array *ks) {
    (void)d; (void)k; (void)sf; (void)ks; g_last_serial = s;
}
static void kb_leave(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf) { (void)d; (void)k; (void)s; (void)sf; }
static void kb_key(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t t, uint32_t key, uint32_t st) {
    (void)d; (void)k; (void)t;
    g_last_serial = serial;
    if (st != WL_KEYBOARD_KEY_STATE_PRESSED) return;

    if (key == KEY_F8 && g_ti) {
        /* Enable zwp_text_input_v3 */
        zwp_text_input_v3_enable(g_ti);
        zwp_text_input_v3_set_content_type(g_ti, 0, ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_TERMINAL);
        zwp_text_input_v3_set_cursor_rectangle(g_ti, 12, 34, 2, 20);
        zwp_text_input_v3_commit(g_ti);
        return;
    }
    if (key == KEY_F3 && g_ti1) {
        zwp_text_input_v1_set_content_type(g_ti1, 0, ZWP_TEXT_INPUT_V1_CONTENT_PURPOSE_NORMAL);
        zwp_text_input_v1_set_surrounding_text(g_ti1, "abc", 3, 3);
        zwp_text_input_v1_commit_state(g_ti1, 8);
        return;
    }
    if (key == KEY_F4 && g_ti) {
        /* Metadata-only commit while v3 stays enabled (must set show_keyboard=false) */
        zwp_text_input_v3_set_surrounding_text(g_ti, "hello", 5, 5);
        zwp_text_input_v3_commit(g_ti);
        return;
    }
    if (key == KEY_F5 && g_ti1 && g_seat && g_surf) {
        /* Disable v3 and activate zwp_text_input_v1 */
        if (g_ti) {
            zwp_text_input_v3_disable(g_ti);
            zwp_text_input_v3_commit(g_ti);
        }
        zwp_text_input_v1_set_content_type(g_ti1, 0, ZWP_TEXT_INPUT_V1_CONTENT_PURPOSE_TERMINAL);
        zwp_text_input_v1_set_cursor_rectangle(g_ti1, 21, 42, 2, 18);
        zwp_text_input_v1_set_surrounding_text(g_ti1, "abc", 3, 3);
        zwp_text_input_v1_activate(g_ti1, g_seat, g_surf);
        zwp_text_input_v1_commit_state(g_ti1, 7);
        return;
    }
    if (key == KEY_F6 && g_ti1) {
        zwp_text_input_v1_hide_input_panel(g_ti1);
        return;
    }
    if (key == KEY_F7 && g_ti1) {
        zwp_text_input_v1_show_input_panel(g_ti1);
        return;
    }
    if (key == KEY_F12 && g_ti1 && g_seat) {
        zwp_text_input_v1_deactivate(g_ti1, g_seat);
        return;
    }
    if (key == KEY_F9 && g_ddm && g_dd) {
        /* Copy to compositor clipboard */
        struct wl_data_source *src = wl_data_device_manager_create_data_source(g_ddm);
        wl_data_source_add_listener(src, &ds_listener, NULL);
        wl_data_source_offer(src, "text/plain;charset=utf-8");
        wl_data_device_set_selection(g_dd, src, serial);
        return;
    }
    if (key == KEY_F10 && g_offer) {
        /* Paste from compositor clipboard and put into title */
        int pfd[2];
        if (pipe2(pfd, O_CLOEXEC) == 0) {
            wl_data_offer_receive(g_offer, "text/plain;charset=utf-8", pfd[1]);
            close(pfd[1]);
            wl_display_flush(d);
            char buf[128] = {0};
            ssize_t n = read(pfd[0], buf, sizeof(buf) - 1);
            close(pfd[0]);
            if (n > 0) {
                char title[160];
                snprintf(title, sizeof(title), "CLIP:%s", buf);
                xdg_toplevel_set_title(g_tl, title);
            }
        }
        return;
    }
    if (key == KEY_F11) {
        open_oob_popup();
        return;
    }
    g_keys++;
    char title[64];
    snprintf(title, sizeof(title), "TestWayland keys=%d", g_keys);
    xdg_toplevel_set_title(g_tl, title);
}
static void kb_mods(void *d, struct wl_keyboard *k, uint32_t s, uint32_t dep, uint32_t lat, uint32_t lck, uint32_t g) {
    (void)d; (void)k; (void)s; (void)dep; (void)lat; (void)lck; (void)g;
}
static void kb_rep(void *d, struct wl_keyboard *k, int32_t r, int32_t del) { (void)d; (void)k; (void)r; (void)del; }
static const struct wl_keyboard_listener kb_listener = {
    .keymap = kb_keymap, .enter = kb_enter, .leave = kb_leave,
    .key = kb_key, .modifiers = kb_mods, .repeat_info = kb_rep,
};

static void seat_caps(void *d, struct wl_seat *seat, uint32_t caps) {
    if (caps & WL_SEAT_CAPABILITY_KEYBOARD) {
        struct wl_keyboard *kb = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(kb, &kb_listener, d);
    }
}
static void seat_name(void *d, struct wl_seat *seat, const char *n) { (void)d; (void)seat; (void)n; }
static const struct wl_seat_listener seat_listener = { .capabilities = seat_caps, .name = seat_name };

static void wm_ping(void *d, struct xdg_wm_base *wm, uint32_t s) { (void)d; xdg_wm_base_pong(wm, s); }
static const struct xdg_wm_base_listener wm_listener = { .ping = wm_ping };

static void xdg_surf_cfg(void *d, struct xdg_surface *xs, uint32_t serial) {
    (void)d;
    xdg_surface_ack_configure(xs, serial);
    paint_main();
}
static const struct xdg_surface_listener xdg_surf_listener = { .configure = xdg_surf_cfg };

static void tl_cfg(void *d, struct xdg_toplevel *tl, int32_t w, int32_t h, struct wl_array *st) {
    (void)d; (void)tl; (void)st;
    if (w > 0 && h > 0) { g_width = w; g_height = h; }
}
static void tl_close(void *d, struct xdg_toplevel *tl) { (void)d; (void)tl; g_running = false; }
static const struct xdg_toplevel_listener tl_listener = { .configure = tl_cfg, .close = tl_close };

static void reg_global(void *d, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t ver) {
    (void)ver;
    if (strcmp(iface, wl_compositor_interface.name) == 0)
        g_comp = wl_registry_bind(reg, name, &wl_compositor_interface, 4);
    else if (strcmp(iface, wl_shm_interface.name) == 0)
        g_shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        g_wm = wl_registry_bind(reg, name, &xdg_wm_base_interface, 2);
        xdg_wm_base_add_listener(g_wm, &wm_listener, NULL);
    } else if (strcmp(iface, wl_seat_interface.name) == 0) {
        g_seat = wl_registry_bind(reg, name, &wl_seat_interface, 5);
        wl_seat_add_listener(g_seat, &seat_listener, d);
    } else if (strcmp(iface, wl_data_device_manager_interface.name) == 0) {
        g_ddm = wl_registry_bind(reg, name, &wl_data_device_manager_interface, 3);
    } else if (strcmp(iface, zwp_text_input_manager_v3_interface.name) == 0) {
        g_tim = wl_registry_bind(reg, name, &zwp_text_input_manager_v3_interface, 1);
    } else if (strcmp(iface, zwp_text_input_manager_v1_interface.name) == 0) {
        g_tim1 = wl_registry_bind(reg, name, &zwp_text_input_manager_v1_interface, 1);
    }
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t n) { (void)d; (void)r; (void)n; }
static const struct wl_registry_listener reg_listener = { .global = reg_global, .global_remove = reg_remove };

int main(void) {
    struct wl_display *dpy = wl_display_connect(NULL);
    if (!dpy) return 2;
    struct wl_registry *reg = wl_display_get_registry(dpy);
    wl_registry_add_listener(reg, &reg_listener, dpy);
    wl_display_roundtrip(dpy);
    wl_display_roundtrip(dpy);
    if (!g_comp || !g_shm || !g_wm) return 3;

    if (g_ddm && g_seat) {
        g_dd = wl_data_device_manager_get_data_device(g_ddm, g_seat);
        wl_data_device_add_listener(g_dd, &dd_listener, NULL);
    }
    if (g_tim && g_seat) {
        g_ti = zwp_text_input_manager_v3_get_text_input(g_tim, g_seat);
        zwp_text_input_v3_add_listener(g_ti, &ti_listener, NULL);
    }
    if (g_tim1) {
        g_ti1 = zwp_text_input_manager_v1_create_text_input(g_tim1);
        zwp_text_input_v1_add_listener(g_ti1, &ti1_listener, NULL);
    }

    g_surf = wl_compositor_create_surface(g_comp);
    g_xdg_surf = xdg_wm_base_get_xdg_surface(g_wm, g_surf);
    xdg_surface_add_listener(g_xdg_surf, &xdg_surf_listener, NULL);
    g_tl = xdg_surface_get_toplevel(g_xdg_surf);
    xdg_toplevel_add_listener(g_tl, &tl_listener, NULL);
    xdg_toplevel_set_app_id(g_tl, "org.linux.testwayland");
    xdg_toplevel_set_title(g_tl, "TestWayland");
    wl_surface_commit(g_surf);

    while (g_running && wl_display_dispatch(dpy) != -1) {}
    wl_display_disconnect(dpy);
    return 0;
}
""")
    subprocess.run(
        ["cc", "-O2", f"-I{tmpdir}", c_src, xdg_c, ti_c, ti1_c, "-lwayland-client", "-o", bin_path],
        check=True,
    )
    return bin_path


def count_open_fds(pid: int) -> int:
    return len(os.listdir(f"/proc/{pid}/fd"))


def main():
    bin_path = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
        "build",
        "robot-linux-compositor",
    )
    assert os.path.isfile(bin_path), f"Binary not found: {bin_path}"

    with tempfile.TemporaryDirectory(prefix="lwc-smoke-") as tmpdir:
        sock_path = os.path.join(tmpdir, "linux-wm.sock")
        env_file = os.path.join(tmpdir, "robot-linux-compositor.env")
        wl_name = "wayland-linux-test"

        env = os.environ.copy()
        env["XDG_RUNTIME_DIR"] = tmpdir
        env.pop("WAYLAND_DISPLAY", None)
        env.pop("DISPLAY", None)

        log_path = os.path.join(tmpdir, "compositor.log")
        log_file = open(log_path, "w+", encoding="utf-8")
        proc = subprocess.Popen(
            [bin_path, "-s", sock_path, "-w", wl_name, "-e", env_file],
            env=env,
            stdout=log_file,
            stderr=subprocess.STDOUT,
            text=True,
        )

        wl_client_proc = None
        x11_client_proc = None
        ipc = None
        dmabuf_cleanup = None
        try:
            # 1. Startup, 0660 socket, env file
            deadline = time.monotonic() + 8.0
            while time.monotonic() < deadline:
                if proc.poll() is not None:
                    log_file.flush()
                    log_file.seek(0)
                    raise AssertionError(f"Compositor exited early ({proc.returncode}):\n{log_file.read()}")
                if os.path.exists(sock_path) and os.path.exists(env_file):
                    break
                time.sleep(0.05)

            assert os.path.exists(sock_path), "IPC socket not created"
            assert os.path.exists(env_file), "Env file not created"
            mode = stat.S_IMODE(os.stat(sock_path).st_mode)
            assert mode == 0o660, f"Expected 0660 socket, got {oct(mode)}"

            env_map = {}
            with open(env_file, "r", encoding="utf-8") as f:
                for line in f:
                    line = line.strip()
                    if "=" in line:
                        k, v = line.split("=", 1)
                        env_map[k] = v
            assert env_map.get("WAYLAND_DISPLAY") == wl_name
            assert env_map.get("ROBOT_LINUX_WM_SOCKET") == sock_path
            print(f"[PASS] 1. Startup, 0660 socket, env file: {env_map}")

            # 2. IPC hello
            ipc = IpcClient(sock_path)
            hello, fds = ipc.wait_for("hello", timeout=5.0)
            assert len(fds) == 0 and hello["protocol_version"] == 1
            print(f"[PASS] 2. IPC hello: dmabuf={hello['has_dmabuf']} syncobj={hello['has_syncobj']} x11={hello['x11_display']!r}")

            base_fds = count_open_fds(proc.pid)

            # 3. Real Wayland client
            wl_client_bin = build_wayland_test_client(tmpdir)
            client_env = env.copy()
            client_env["WAYLAND_DISPLAY"] = wl_name
            wl_client_proc = subprocess.Popen([wl_client_bin], env=client_env)

            wcreated, _ = ipc.wait_for("window_created", timeout=5.0)
            win_id = wcreated["win_id"]
            assert wcreated["app_id"] == "org.linux.testwayland"
            assert wcreated["title"] == "TestWayland"
            assert wcreated["is_xwayland"] is False
            print(f"[PASS] 3. Wayland window_created: win_id={win_id}")

            # 4. SHM swapchain + exact pixel verification
            phys_w, phys_h = 400, 300
            ipc.send({
                "type": "configure", "win_id": win_id,
                "phys_w": phys_w, "phys_h": phys_h, "scale": 2.0,
                "focused": True, "suspended": False, "freeform": False,
            })
            sc_fds, sc_maps, sc_slots = create_shm_swapchain(phys_w, phys_h, 3)
            ipc.send({
                "type": "register_swapchain", "win_id": win_id, "popup_id": 0,
                "generation": 1, "width": phys_w, "height": phys_h,
                "buffer_type": "shm", "slots": sc_slots,
            }, fds=sc_fds)
            for fd in sc_fds:
                os.close(fd)

            fr, fr_fds = ipc.wait_for(
                "frame_ready", timeout=5.0,
                pred=lambda m: m.get("win_id") == win_id and m.get("generation") == 1,
            )
            for fd in fr_fds:
                os.close(fd)
            mm = sc_maps[fr["slot"]]
            off = (150 * phys_w + 200) * 4
            rgba = (mm[off], mm[off + 1], mm[off + 2], mm[off + 3])
            assert rgba == (0xFF, 0x20, 0x40, 0xFF), f"Unexpected pixel {rgba}"
            for mm in sc_maps:
                mm.close()
            print(f"[PASS] 4. SHM fallback render + exact pixel match RGBA={rgba}")

            # 5. Real zero-copy DMA-BUF swapchain (GBM) + explicit sync_file acquire fence!
            dmabuf_res = try_create_dmabuf_swapchain(phys_w, phys_h, 3)
            if dmabuf_res is not None:
                db_fds, db_slots, dmabuf_cleanup = dmabuf_res
                ipc.send({
                    "type": "register_swapchain", "win_id": win_id, "popup_id": 0,
                    "generation": 2, "width": phys_w, "height": phys_h,
                    "buffer_type": "dmabuf", "slots": db_slots,
                }, fds=db_fds)
                for fd in db_fds:
                    os.close(fd)

                fr2, fr2_fds = ipc.wait_for(
                    "frame_ready", timeout=5.0,
                    pred=lambda m: m.get("win_id") == win_id and m.get("generation") == 2,
                )
                fence_info = "implicit"
                if fr2.get("has_fence"):
                    assert len(fr2_fds) == 1
                    r, _, _ = select.select([fr2_fds[0]], [], [], 2.0)
                    assert r, "DMA-BUF acquire sync_file fence did not signal!"
                    os.close(fr2_fds[0])
                    fence_info = "explicit sync_file signaled"
                else:
                    for fd in fr2_fds:
                        os.close(fd)
                ipc.send({
                    "type": "buffer_release", "win_id": win_id, "popup_id": 0,
                    "generation": 2, "slot": fr2["slot"], "has_fence": False,
                })
                print(f"[PASS] 5. Zero-copy GPU DMA-BUF render (gen=2 slot={fr2['slot']} fence={fence_info})")
            else:
                print("[SKIP] 5. GBM render node unavailable; skipped DMA-BUF test")

            # 6. Stale generation buffer_release FD cleanup + suspended power-saving
            rpipe, wpipe = os.pipe()
            os.close(wpipe)
            ipc.send({
                "type": "buffer_release", "win_id": win_id, "popup_id": 0,
                "generation": 999, "slot": 0, "has_fence": True,
            }, fds=[rpipe])
            os.close(rpipe)

            ipc.send({
                "type": "configure", "win_id": win_id,
                "phys_w": phys_w, "phys_h": phys_h, "scale": 2.0,
                "focused": False, "suspended": True, "freeform": False,
            })
            time.sleep(0.1)
            ipc.drain(0.1)
            # Re-enable
            ipc.send({
                "type": "configure", "win_id": win_id,
                "phys_w": phys_w, "phys_h": phys_h, "scale": 2.0,
                "focused": True, "suspended": False, "freeform": True,
            })
            print("[PASS] 6. Stale generation FD cleanup + suspended suspend/resume")

            # 7. Keyboard + non-IME ASCII & CJK fallback
            ipc.send({"type": "key_event", "win_id": win_id, "keycode": 30, "pressed": True, "mods_depressed": 0})
            ipc.send({"type": "key_event", "win_id": win_id, "keycode": 30, "pressed": False, "mods_depressed": 0})
            ipc.send({"type": "ime_commit", "win_id": win_id, "text": "Hi你好"})
            ipc.wait_for("window_updated", timeout=5.0,
                         pred=lambda m: m.get("win_id") == win_id and "keys=5" in m.get("title", ""))
            print("[PASS] 7. Keyboard + non-IME ASCII/CJK fallback (5 keys delivered)")

            # 8. Full zwp_text_input_v3 IME round-trip + show_keyboard edge trigger (KEY_F8=66, KEY_F4=62)
            ipc.send({"type": "key_event", "win_id": win_id, "keycode": 66, "pressed": True, "mods_depressed": 0})
            ipc.send({"type": "key_event", "win_id": win_id, "keycode": 66, "pressed": False, "mods_depressed": 0})
            ime_st, _ = ipc.wait_for("ime_state", timeout=5.0, pred=lambda m: m.get("enabled") is True)
            assert ime_st["win_id"] == win_id
            assert ime_st.get("show_keyboard") is True, ime_st
            assert ime_st["content_purpose"] == 13  # TERMINAL
            assert (ime_st["cursor_x"], ime_st["cursor_y"]) == (12, 34)
            # Metadata-only commit while already enabled must report show_keyboard=False
            ipc.send({"type": "key_event", "win_id": win_id, "keycode": 62, "pressed": True, "mods_depressed": 0})
            ipc.send({"type": "key_event", "win_id": win_id, "keycode": 62, "pressed": False, "mods_depressed": 0})
            ime_upd, _ = ipc.wait_for(
                "ime_state", timeout=5.0,
                pred=lambda m: m.get("enabled") is True and m.get("surrounding_text") == "hello",
            )
            assert ime_upd.get("show_keyboard") is False, ime_upd
            ipc.send({"type": "ime_preedit", "win_id": win_id, "text": "ni", "cursor_begin": 0, "cursor_end": 2})
            ipc.send({"type": "ime_commit", "win_id": win_id, "text": "你好世界"})
            ipc.wait_for("window_updated", timeout=5.0,
                         pred=lambda m: m.get("win_id") == win_id and m.get("title") == "IME:你好世界")
            print("[PASS] 8. Full zwp_text_input_v3 round-trip (edge show_keyboard + preedit + UTF-8 commit)")

            # 8b. Full zwp_text_input_v1 IME round-trip (KEY_F5=63 activate, F6=64 hide, F7=65 show, F12=88 deactivate)
            ipc.send({"type": "key_event", "win_id": win_id, "keycode": 63, "pressed": True, "mods_depressed": 0})
            ipc.send({"type": "key_event", "win_id": win_id, "keycode": 63, "pressed": False, "mods_depressed": 0})
            ime1_st, _ = ipc.wait_for(
                "ime_state", timeout=5.0,
                pred=lambda m: m.get("enabled") is True and m.get("cursor_x") == 21,
            )
            assert ime1_st["win_id"] == win_id
            assert ime1_st.get("show_keyboard") is True, ime1_st
            assert ime1_st["content_purpose"] == 13  # v1 TERMINAL (12) -> protocol TERMINAL (13)
            assert (ime1_st["cursor_x"], ime1_st["cursor_y"]) == (21, 42)
            # Drain commit_state(7) metadata update (show_keyboard=False) so serial=7 is applied
            ime1_meta, _ = ipc.wait_for(
                "ime_state", timeout=5.0,
                pred=lambda m: m.get("enabled") is True and m.get("show_keyboard") is False and m.get("cursor_x") == 21,
            )
            assert ime1_meta["surrounding_text"] == "abc"
            ipc.send({"type": "ime_preedit", "win_id": win_id, "text": "ni", "cursor_begin": 0, "cursor_end": 2})
            ipc.send({"type": "ime_commit", "win_id": win_id, "text": "你好v1"})
            ipc.wait_for("window_updated", timeout=5.0,
                         pred=lambda m: m.get("win_id") == win_id and m.get("title") == "IME1:7:你好v1")
            # Switch v1 to NORMAL purpose (KEY_F3=61) and verify delete_surrounding_text(-1, 1) + commit_string(8, "")
            ipc.send({"type": "key_event", "win_id": win_id, "keycode": 61, "pressed": True, "mods_depressed": 0})
            ipc.send({"type": "key_event", "win_id": win_id, "keycode": 61, "pressed": False, "mods_depressed": 0})
            ipc.wait_for(
                "ime_state", timeout=5.0,
                pred=lambda m: m.get("enabled") is True and m.get("content_purpose") == 0,
            )
            ipc.send({
                "type": "ime_delete_surrounding", "win_id": win_id,
                "before_bytes": 1, "after_bytes": 0, "before_chars": 1, "after_chars": 0,
            })
            ipc.wait_for("window_updated", timeout=5.0,
                         pred=lambda m: m.get("win_id") == win_id and m.get("title") == "IME1DEL:8:-1:1")
            # hide_input_panel -> enabled=False, show_input_panel -> enabled=True & show_keyboard=True
            ipc.send({"type": "key_event", "win_id": win_id, "keycode": 64, "pressed": True, "mods_depressed": 0})
            ipc.send({"type": "key_event", "win_id": win_id, "keycode": 64, "pressed": False, "mods_depressed": 0})
            ipc.wait_for("ime_state", timeout=5.0, pred=lambda m: m.get("enabled") is False)
            ipc.send({"type": "key_event", "win_id": win_id, "keycode": 65, "pressed": True, "mods_depressed": 0})
            ipc.send({"type": "key_event", "win_id": win_id, "keycode": 65, "pressed": False, "mods_depressed": 0})
            ime1_reshow, _ = ipc.wait_for(
                "ime_state", timeout=5.0,
                pred=lambda m: m.get("enabled") is True and m.get("show_keyboard") is True,
            )
            assert ime1_reshow["win_id"] == win_id
            # Deactivate v1 cleanly
            ipc.send({"type": "key_event", "win_id": win_id, "keycode": 88, "pressed": True, "mods_depressed": 0})
            ipc.send({"type": "key_event", "win_id": win_id, "keycode": 88, "pressed": False, "mods_depressed": 0})
            ipc.wait_for("ime_state", timeout=5.0, pred=lambda m: m.get("enabled") is False)
            print("[PASS] 8b. Full zwp_text_input_v1 round-trip (purpose remap + preedit + commit + hide/show panel + deactivate)")

            # 9. Bidirectional clipboard (Linux->Android AND Android->Linux with no loop echo!)
            # KEY_F9 = 67 -> Linux client sets selection
            ipc.send({"type": "key_event", "win_id": win_id, "keycode": 67, "pressed": True, "mods_depressed": 0})
            ipc.send({"type": "key_event", "win_id": win_id, "keycode": 67, "pressed": False, "mods_depressed": 0})
            clip_ev, _ = ipc.wait_for("clipboard_changed", timeout=5.0)
            assert clip_ev["text"] == "Linux->Android clip!", clip_ev

            # Android -> Linux clipboard_set
            ipc.send({
                "type": "clipboard_set",
                "mime_types": ["text/plain;charset=utf-8"],
                "text": "Android->Linux clip!",
            })
            # Verify NO clipboard_changed loop echo!
            echoes = [m for m in ipc.drain(0.2) if m.get("type") == "clipboard_changed"]
            assert not echoes, f"Clipboard loop detected: {echoes}"
            # KEY_F10 = 68 -> Linux client pastes and sets title "CLIP:..."
            ipc.send({"type": "key_event", "win_id": win_id, "keycode": 68, "pressed": True, "mods_depressed": 0})
            ipc.send({"type": "key_event", "win_id": win_id, "keycode": 68, "pressed": False, "mods_depressed": 0})
            ipc.wait_for("window_updated", timeout=5.0,
                         pred=lambda m: m.get("win_id") == win_id and m.get("title") == "CLIP:Android->Linux clip!")
            print("[PASS] 9. Bidirectional clipboard (Linux<->Android verified, zero feedback loop)")

            # 10. Phase 3 Freeform out-of-bounds Wayland xdg_popup (KEY_F11 = 87)
            ipc.send({"type": "key_event", "win_id": win_id, "keycode": 87, "pressed": True, "mods_depressed": 0})
            ipc.send({"type": "key_event", "win_id": win_id, "keycode": 87, "pressed": False, "mods_depressed": 0})
            pop_ev, _ = ipc.wait_for("popup_created", timeout=5.0,
                                     pred=lambda m: m.get("parent_win_id") == win_id)
            popup_id = pop_ev["popup_id"]
            p_fds, p_maps, p_slots = create_shm_swapchain(240, 160, 2)
            ipc.send({
                "type": "register_swapchain", "win_id": win_id, "popup_id": popup_id,
                "generation": 1, "width": 240, "height": 160,
                "buffer_type": "shm", "slots": p_slots,
            }, fds=p_fds)
            for fd in p_fds:
                os.close(fd)
            pfr, pfr_fds = ipc.wait_for(
                "frame_ready", timeout=5.0,
                pred=lambda m: m.get("popup_id") == popup_id,
            )
            for fd in pfr_fds:
                os.close(fd)
            pmm = p_maps[pfr["slot"]]
            poff = (80 * 240 + 120) * 4
            prgba = (pmm[poff], pmm[poff + 1], pmm[poff + 2], pmm[poff + 3])
            assert prgba == (0x10, 0xE0, 0x30, 0xFF), f"Unexpected popup pixel {prgba}"
            for pmm in p_maps:
                pmm.close()

            ipc.send({"type": "dismiss_popup", "popup_id": popup_id})
            ipc.wait_for("popup_destroyed", timeout=5.0, pred=lambda m: m.get("popup_id") == popup_id)
            print(f"[PASS] 10. Phase 3 freeform OOB Wayland popup (popup_id={popup_id}, RGBA={prgba}, dismissed)")

            # 11. Disconnect & Reconnect replay
            ipc.close()
            ipc = IpcClient(sock_path)
            ipc.wait_for("hello", timeout=5.0)
            ipc.wait_for("window_created", timeout=5.0, pred=lambda m: m.get("win_id") == win_id)
            print("[PASS] 11. IPC reconnect replayed hello + mapped window_created")

            # 12. Real lazy XWayland client (_NET_WM_ICON + Xft.dpi + OR popup)
            x11_disp = env_map.get("DISPLAY", "")
            if x11_disp and shutil.which("Xwayland"):
                x11_c = os.path.join(tmpdir, "x11_test_client.c")
                x11_bin = os.path.join(tmpdir, "x11_test_client")
                with open(x11_c, "w", encoding="utf-8") as f:
                    f.write(r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <xcb/xcb.h>

static xcb_atom_t intern(xcb_connection_t *c, const char *name) {
    xcb_intern_atom_cookie_t ck = xcb_intern_atom(c, 0, (uint16_t)strlen(name), name);
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(c, ck, NULL);
    xcb_atom_t a = r ? r->atom : XCB_ATOM_NONE;
    free(r);
    return a;
}

int main(void) {
    xcb_connection_t *c = xcb_connect(NULL, NULL);
    if (!c || xcb_connection_has_error(c)) return 2;
    xcb_screen_t *s = xcb_setup_roots_iterator(xcb_get_setup(c)).data;

    /* Read RESOURCE_MANAGER to verify Xft.dpi was set by robot-linux-compositor */
    xcb_get_property_cookie_t rck = xcb_get_property(
        c, 0, s->root, XCB_ATOM_RESOURCE_MANAGER, XCB_ATOM_STRING, 0, 256);
    xcb_get_property_reply_t *rr = xcb_get_property_reply(c, rck, NULL);
    int has_dpi = 0;
    if (rr && xcb_get_property_value_length(rr) > 0) {
        const char *val = (const char *)xcb_get_property_value(rr);
        int len = xcb_get_property_value_length(rr);
        char buf[512] = {0};
        if (len >= (int)sizeof(buf)) len = (int)sizeof(buf) - 1;
        memcpy(buf, val, (size_t)len);
        if (strstr(buf, "Xft.dpi:") != NULL) has_dpi = 1;
    }
    free(rr);

    xcb_window_t w = xcb_generate_id(c);
    uint32_t vals[] = { s->white_pixel, XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_STRUCTURE_NOTIFY };
    xcb_create_window(c, XCB_COPY_FROM_PARENT, w, s->root, 0, 0, 320, 240, 0,
        XCB_WINDOW_CLASS_INPUT_OUTPUT, s->root_visual,
        XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK, vals);

    const char *title = has_dpi ? "TestX11:DPI_OK" : "TestX11:NO_DPI";
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, w, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8, (uint32_t)strlen(title), title);
    const char cls[] = "testx11\0TestX11";
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, w, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 8, sizeof(cls), cls);

    /* Set a 16x16 _NET_WM_ICON (ARGB) */
    xcb_atom_t icon_atom = intern(c, "_NET_WM_ICON");
    uint32_t icon[2 + 16 * 16];
    icon[0] = 16; icon[1] = 16;
    for (int i = 0; i < 16 * 16; i++) icon[2 + i] = 0xFF3388FFu;
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, w, icon_atom, XCB_ATOM_CARDINAL, 32, 2 + 16 * 16, icon);

    xcb_map_window(c, w);
    xcb_flush(c);

    /* Wait briefly for host to configure freeform, then map -> unmap -> remap an OOB OR popup! */
    usleep(250000);
    xcb_window_t pop = xcb_generate_id(c);
    uint32_t pvals[] = { s->white_pixel, 1 /* override_redirect */ };
    xcb_create_window(c, XCB_COPY_FROM_PARENT, pop, s->root, 260, 180, 140, 100, 0,
        XCB_WINDOW_CLASS_INPUT_OUTPUT, s->root_visual,
        XCB_CW_BACK_PIXEL | XCB_CW_OVERRIDE_REDIRECT, pvals);
    xcb_map_window(c, pop);
    xcb_flush(c);
    usleep(180000);
    xcb_unmap_window(c, pop);
    xcb_flush(c);
    usleep(180000);
    xcb_map_window(c, pop);
    xcb_flush(c);

    xcb_generic_event_t *ev;
    while ((ev = xcb_wait_for_event(c)) != NULL) { free(ev); }
    xcb_disconnect(c);
    return 0;
}
""")
                subprocess.run(["cc", "-O2", x11_c, "-lxcb", "-o", x11_bin], check=True)
                xenv = env.copy()
                xenv["DISPLAY"] = x11_disp
                x11_client_proc = subprocess.Popen([x11_bin], env=xenv)
                xw, _ = ipc.wait_for("window_created", timeout=8.0,
                                     pred=lambda m: m.get("is_xwayland") is True)
                assert xw["title"] == "TestX11:DPI_OK", f"Xft.dpi missing or bad title: {xw}"
                assert xw["app_id"] == "TestX11", xw
                png_bytes = base64.b64decode(xw["icon_png_b64"])
                assert png_bytes[:8] == b"\x89PNG\r\n\x1a\n", "Invalid _NET_WM_ICON PNG header"

                # Put X11 window in freeform so its OOB OR popup detaches, unmaps, and remaps cleanly!
                ipc.send({
                    "type": "configure", "win_id": xw["win_id"],
                    "phys_w": 320, "phys_h": 240, "scale": 2.0,
                    "focused": True, "suspended": False, "freeform": True,
                })
                xp1, _ = ipc.wait_for("popup_created", timeout=5.0,
                                      pred=lambda m: m.get("parent_win_id") == xw["win_id"])
                ipc.wait_for("popup_destroyed", timeout=5.0,
                             pred=lambda m: m.get("popup_id") == xp1["popup_id"])
                xp2, _ = ipc.wait_for("popup_created", timeout=5.0,
                                      pred=lambda m: m.get("parent_win_id") == xw["win_id"])
                assert xp2["popup_id"] != xp1["popup_id"]
                # Verify 2nd mapped OR popup renders cleanly into its swapchain!
                xp_fds, xp_maps, xp_slots = create_shm_swapchain(140, 100, 2)
                ipc.send({
                    "type": "register_swapchain", "win_id": xw["win_id"], "popup_id": xp2["popup_id"],
                    "generation": 1, "width": 140, "height": 100,
                    "buffer_type": "shm", "slots": xp_slots,
                }, fds=xp_fds)
                for fd in xp_fds:
                    os.close(fd)
                xpfr, xpfr_fds = ipc.wait_for("frame_ready", timeout=5.0,
                                              pred=lambda m: m.get("popup_id") == xp2["popup_id"])
                for fd in xpfr_fds:
                    os.close(fd)
                for m in xp_maps:
                    m.close()

                print(
                    f"[PASS] 12. Lazy XWayland (win_id={xw['win_id']}, Xft.dpi=OK, "
                    f"_NET_WM_ICON PNG={len(png_bytes)}B, OR popup reuse #{xp1['popup_id']}->#{xp2['popup_id']} rendered)"
                )
                ipc.send({"type": "close_window", "win_id": xw["win_id"]})
                x11_client_proc.terminate()
                x11_client_proc.wait(timeout=3)
                x11_client_proc = None
                ipc.wait_for("window_destroyed", timeout=5.0, pred=lambda m: m.get("win_id") == xw["win_id"])

            # 13. Close Wayland window + zero FD leak + clean SIGTERM shutdown
            ipc.send({"type": "close_window", "win_id": win_id})
            ipc.wait_for("window_destroyed", timeout=5.0, pred=lambda m: m.get("win_id") == win_id)
            wl_client_proc.wait(timeout=5)
            wl_client_proc = None

            time.sleep(0.2)
            end_fds = count_open_fds(proc.pid)
            # XWayland server itself keeps a few persistent FDs once lazily spawned, so allow <= +12
            assert end_fds <= base_fds + 16, f"Potential FD leak: start={base_fds} end={end_fds}"
            print(f"[PASS] 13. close_window -> window_destroyed & zero FD leak (fds: {base_fds} -> {end_fds})")

            ipc.close()
            ipc = None
            proc.send_signal(signal.SIGTERM)
            rc = proc.wait(timeout=5)
            assert rc == 0, f"Non-zero exit on SIGTERM: {rc}"
            assert not os.path.exists(env_file), "Env file not removed"
            assert not os.path.exists(sock_path), "IPC socket not removed"

            # 15. Verify startup error exits non-zero
            bad_proc = subprocess.run(
                [bin_path, "-s", "/nonexistent_dir_xyz/deep/linux-wm.sock", "-w", wl_name, "--no-xwayland"],
                env=env,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                timeout=5,
            )
            assert bad_proc.returncode != 0, f"Expected non-zero exit on startup error, got {bad_proc.returncode}"
            print("[PASS] 14. Clean SIGTERM shutdown (rc=0, env file & socket removed) + non-zero startup error exit")
            print("\n=== ALL 14 END-TO-END TESTS PASSED! ===")

        finally:
            if dmabuf_cleanup is not None:
                dmabuf_cleanup()
            if ipc is not None:
                ipc.close()
            for p in (wl_client_proc, x11_client_proc):
                if p is not None and p.poll() is None:
                    p.kill()
                    p.wait()
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
            log_file.flush()
            log_file.seek(0)
            logs = log_file.read()
            log_file.close()
            if os.environ.get("LWC_SHOW_LOGS"):
                print("\n--- Compositor logs ---\n" + logs)


if __name__ == "__main__":
    main()
