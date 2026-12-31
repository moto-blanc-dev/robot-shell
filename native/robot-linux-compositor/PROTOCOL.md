# `robot-linux-compositor` Wire Protocol (`linux-wm.sock`)

Protocol version: **1**

`robot-linux-compositor` is an isolated headless Wayland + lazy XWayland nested compositor running on the Linux host (separate from `robot-wm`'s physical DRM/KMS Wayland display, which remains dedicated to Waydroid). It bridges every native Linux Wayland and X11/XWayland window to Android's privileged `LinuxHost` app over a single Unix domain stream socket using zero-copy DMA-BUF swapchains (`SCM_RIGHTS`) and explicit/implicit sync fences.

---

## 1. Paths, Environment File & CLI

### Runtime Paths
- **IPC socket (default):** `/run/robot-bridge/linux-wm.sock`
  - Override via `-s, --socket <path>` or `ROBOT_LINUX_WM_SOCKET`.
  - Socket type: `AF_UNIX`, `SOCK_STREAM`, mode `0660`.
  - Access control: `SO_PEERCRED` check on `accept()`. Only UID `0` (root), UID `1000` (host `hcg` / Android `android.uid.system`), or `getuid()` are permitted. All other peers are closed immediately.
  - Connection model: Single active Android host client. If a new authorized client connects (e.g., `LinuxHost` service restart), the previous client is closed cleanly, stale swapchains are released, and `hello` + current `window_created` / `popup_created` events are replayed to resynchronize state.
- **Wayland socket (default):** `wayland-linux` (in `$XDG_RUNTIME_DIR/wayland-linux`)
  - Override via `-w, --wayland-display <name>` or `ROBOT_LINUX_WAYLAND_DISPLAY`.
- **XWayland display:** Created lazily via `wlr_xwayland_create(..., true)`. Typically `:0` or `:1` (exact value exported in the env file).
- **Environment file (default):** `$XDG_RUNTIME_DIR/robot-linux-compositor.env`
  - Override via `-e, --env-file <path>` or `ROBOT_LINUX_ENV_FILE`.
  - Written atomically (`.tmp` + `rename()`, mode `0644`) once the Wayland socket, XWayland socket (if enabled), and IPC socket are ready; removed on clean shutdown.
  - Format (POSIX `sh` sourceable, one `KEY=VALUE` per line):
    ```sh
    WAYLAND_DISPLAY=wayland-linux
    DISPLAY=:0
    ROBOT_LINUX_WM_SOCKET=/run/robot-bridge/linux-wm.sock
    ```
    (`DISPLAY` contains the exact display name assigned by `wlr_xwayland`, e.g. `:0` or `:1`, and is omitted if `--no-xwayland` is passed.)

### CLI Flags
```text
robot-linux-compositor [options]
  -s, --socket <path>           IPC socket path (default: /run/robot-bridge/linux-wm.sock)
  -w, --wayland-display <name>  Wayland display socket name (default: wayland-linux)
  -e, --env-file <path>         Environment file path (default: $XDG_RUNTIME_DIR/robot-linux-compositor.env)
  -r, --render-node <path>      DRM render node path (default: auto / /dev/dri/renderD128)
      --no-xwayland             Disable lazy XWayland support
  -d, --debug                   Enable verbose WLR_DEBUG logging
  -h, --help                    Print help and exit
```

---

## 2. Wire Framing & `SCM_RIGHTS` Rules

Every message in both directions uses identical length-prefixed JSON framing over `AF_UNIX SOCK_STREAM`:

```text
+-----------------------------------+-----------------------------------+
| uint32_t payload_len (LE, 4 bytes)| UTF-8 JSON object (payload_len B) |
+-----------------------------------+-----------------------------------+
  + optional SOL_SOCKET / SCM_RIGHTS ancillary control message (fd_count FDs)
```

### Strict Rules
1. `payload_len` is an unsigned 32-bit little-endian integer: `1 <= payload_len <= 65536` (`LINUX_WM_MAX_PAYLOAD`). A zero or oversized length is a fatal protocol error; the connection is closed.
2. Payload is a single UTF-8 JSON object (not NUL-terminated on the wire) containing:
   - `"type"`: string identifying the message type (required).
   - `"fd_count"`: integer number of file descriptors attached to this message via `SCM_RIGHTS` (`0` to `LINUX_WM_MAX_FDS` = `8`; defaults to `0` if omitted).
3. **Sending FDs:** Whenever `fd_count > 0`, the sender MUST transmit the 4-byte length header (and JSON payload) starting in a single `sendmsg(MSG_NOSIGNAL)` call carrying all `fd_count` FDs in one `SCM_RIGHTS` `cmsghdr`. If `sendmsg()` performs a short write of the payload bytes, the remaining bytes are written with plain `send()` (no `SCM_RIGHTS`).
4. **Receiving FDs:** The receiver MUST read with `recvmsg(MSG_CMSG_CLOEXEC)` and maintain:
   - a byte buffer for incoming stream bytes, and
   - a FIFO queue of received file descriptors.
   When a complete `[payload_len][json]` message is decoded, the receiver pops **exactly** `fd_count` FDs from the FIFO queue in arrival order. If fewer than `fd_count` FDs are available after the full JSON payload has arrived, it is a protocol error.
5. **Zero FD Leak Guarantee:** Every popped FD is owned by the receiver and MUST be closed when no longer needed (including on stale `generation`, unknown `win_id`/`popup_id`, parse errors, or socket disconnect). On disconnect, all unread FDs in the FIFO queue MUST be closed.
6. **64-bit Integers:** DRM format modifiers (`modifier`) are unsigned 64-bit integers (`uint64_t`, e.g., `DRM_FORMAT_MOD_INVALID = 0x00ffffffffffffff` = `72057594037927935`). Both ends MUST serialize/parse `modifier` as 64-bit integer (`int64_t`/`uint64_t`), NOT IEEE-754 `double`. (Host also accepts hex string `"0x..."` if ever supplied, while always serializing standard JSON integer.)

---

## 3. Coordinate Systems & Scaling

- **Physical pixels (`phys_w`, `phys_h`, swapchain `width`, `height`):** Actual Android `SurfaceView` / `AHardwareBuffer` pixel dimensions (after excluding Android system bars, display cutouts, and IME insets).
- **Logical coordinates (`scale`, `init_w`/`init_h`, `min_w`/`max_w`, `popup` `x/y/width/height`, `touch_event` `x/y`, `pointer_event` `x/y`, `ime_state` `cursor_*`):** Wayland surface-local logical pixels.
  - Conversion: `logical_w = max(1, lround(phys_w / scale))`, `logical_h = max(1, lround(phys_h / scale))`.
  - Default scale when not yet configured: `2.0` (`LINUX_WM_DEFAULT_SCALE`).
- **Swapchain orientation & pixel format:**
  - Android allocates triple-buffered `AHardwareBuffer` with `AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM` and usage `AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT | AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY`.
  - From `cros_gralloc_handle_t` (`minigbm_gbm_mesa`), Android extracts `fds[0]`, `format` (typically `DRM_FORMAT_ABGR8888 = 0x34324241 = 875708993`), `strides[0]`, `offsets[0]`, `format_modifier`.

---

## 4. Host → Android Messages

### 4.1 `hello`
Sent immediately upon authorized client connection, before replaying any mapped windows/popups.
```json
{
  "type": "hello",
  "protocol_version": 1,
  "wayland_display": "wayland-linux",
  "x11_display": ":0",
  "has_dmabuf": true,
  "has_syncobj": true,
  "fd_count": 0
}
```
- `x11_display`: `""` if XWayland is disabled.

### 4.2 `window_created`
Sent when a Wayland `xdg_toplevel` or managed XWayland window maps (or on reconnect replay).
```json
{
  "type": "window_created",
  "win_id": 1,
  "app_id": "foot",
  "title": "foot",
  "pid": 4120,
  "is_xwayland": false,
  "parent_win_id": 0,
  "is_modal": false,
  "min_w": 0,
  "min_h": 0,
  "max_w": 0,
  "max_h": 0,
  "init_w": 540,
  "init_h": 1100,
  "icon_png_b64": "",
  "fd_count": 0
}
```
- `win_id`: Monotonic `uint32_t` (`>= 1`).
- `parent_win_id`: `0` for top-level windows; `> 0` for transient/dialog windows (`xdg_toplevel.parent` or X11 `WM_TRANSIENT_FOR`).
- `is_modal`: `true` if modal (`_NET_WM_STATE_MODAL` or `xdg_dialog_v1`).
- `icon_png_b64`: Base64-encoded PNG (from X11 `_NET_WM_ICON` or `xdg_toplevel_icon_v1`), or `""` if unavailable.

### 4.3 `window_updated`
Sent when title, `app_id`, size hints, or window icon changes.
```json
{
  "type": "window_updated",
  "win_id": 1,
  "app_id": "org.mozilla.firefox",
  "title": "Mozilla Firefox",
  "min_w": 300,
  "min_h": 200,
  "max_w": 0,
  "max_h": 0,
  "icon_changed": false,
  "icon_png_b64": "",
  "fd_count": 0
}
```
- If `icon_changed` is `false`, Android should keep any previously decoded icon for this window.

### 4.4 `window_destroyed`
Sent when a mapped window unmaps permanently or is destroyed.
```json
{
  "type": "window_destroyed",
  "win_id": 1,
  "fd_count": 0
}
```

### 4.5 `window_activate_request`
Sent when a Linux app requests focus/foreground activation via `xdg_activation_v1` or X11 `_NET_ACTIVE_WINDOW`.
```json
{
  "type": "window_activate_request",
  "win_id": 1,
  "fd_count": 0
}
```

### 4.6 `frame_ready`
Sent after the compositor finishes compositing a window (or Phase 3 popup) into an idle swapchain slot.
```json
{
  "type": "frame_ready",
  "win_id": 1,
  "popup_id": 0,
  "generation": 3,
  "slot": 1,
  "width": 1080,
  "height": 2300,
  "has_fence": true,
  "fd_count": 1
}
```
- Target identification:
  - For a window: `popup_id == 0`, `win_id > 0`.
  - For a Phase 3 out-of-bounds popup: `popup_id > 0`, `win_id == parent_win_id`.
- `has_fence`:
  - `true` → `fd_count == 1`; the single `SCM_RIGHTS` FD is a Linux `sync_file` acquire fence FD passed directly to `ASurfaceTransaction_setBufferWithRelease()`.
  - `false` → `fd_count == 0`; Android passes `-1` as `acquire_fence_fd` (implicit GPU synchronization).

### 4.7 `popup_created` (Phase 3 — Freeform Out-of-Bounds Popups)
Sent only when the parent window is configured with `"freeform": true` and a Wayland `xdg_popup` or X11 `override_redirect` menu extends outside the parent window bounds.
```json
{
  "type": "popup_created",
  "popup_id": 1,
  "parent_win_id": 1,
  "x": 120,
  "y": 40,
  "width": 240,
  "height": 320,
  "fd_count": 0
}
```
- `x`, `y`, `width`, `height`: logical coordinates relative to the parent window's top-left corner `(0, 0)`. (`x`, `y` may be negative.)
- Android creates a `PopupWindow` / sub-panel with its own `ASurfaceControl` and sends `register_swapchain` with `"popup_id": <popup_id>, "win_id": <parent_win_id>`.

### 4.8 `popup_repositioned` (Phase 3)
```json
{
  "type": "popup_repositioned",
  "popup_id": 1,
  "parent_win_id": 1,
  "x": 140,
  "y": 48,
  "width": 240,
  "height": 360,
  "fd_count": 0
}
```

### 4.9 `popup_destroyed` (Phase 3)
```json
{
  "type": "popup_destroyed",
  "popup_id": 1,
  "parent_win_id": 1,
  "fd_count": 0
}
```

### 4.10 `ime_state` (Phase 2)
Emitted whenever the focused window's `zwp_text_input_v3` or `zwp_text_input_v1` state changes (enable/activate, disable/deactivate, `show_input_panel`/`hide_input_panel`, commit, or focus switch).
```json
{
  "type": "ime_state",
  "win_id": 1,
  "enabled": true,
  "show_keyboard": true,
  "content_hint": 0,
  "content_purpose": 0,
  "cursor_x": 40,
  "cursor_y": 120,
  "cursor_w": 2,
  "cursor_h": 24,
  "surrounding_text": "",
  "surrounding_cursor": 0,
  "surrounding_anchor": 0,
  "fd_count": 0
}
```
- `show_keyboard`: `true` on activation transitions (`false -> true`), window focus transitions, or explicit `zwp_text_input_v1.show_input_panel` requests; `false` on metadata-only updates (e.g. cursor/surrounding updates while already enabled) so a user-dismissed Android soft keyboard is not forcibly reopened.
- `content_hint`: `zwp_text_input_v3` bitmask (`LINUX_WM_IME_HINT_*`).
- `content_purpose`: `zwp_text_input_v3` enum `0..13` (`LINUX_WM_IME_PURPOSE_*`; `zwp_text_input_v1` purposes are normalized into the same enum space).
- `cursor_x/y/w/h`: logical window-local cursor rectangle.

### 4.11 `clipboard_changed` (Phase 2)
Emitted when a Linux Wayland or XWayland client sets the seat selection (not echoed back when the selection originated from Android's `clipboard_set`).
```json
{
  "type": "clipboard_changed",
  "mime_types": ["text/plain;charset=utf-8", "text/plain"],
  "text": "hello from linux",
  "serial": 7,
  "fd_count": 0
}
```
- `text`: UTF-8 plain text (truncated to `LINUX_WM_CLIPBOARD_MAX_BYTES = 49152` bytes so the frame remains below 64 KiB).

---

## 5. Android → Host Messages

### 5.1 `configure`
Sent on Activity creation, fold/unfold resize, rotation, split-screen/freeform resize, IME inset change, focus change, or background suspend/resume.
```json
{
  "type": "configure",
  "win_id": 1,
  "phys_w": 1080,
  "phys_h": 2300,
  "scale": 2.0,
  "focused": true,
  "suspended": false,
  "freeform": false,
  "fd_count": 0
}
```
- Host updates the window's logical size (`round(phys_w / scale)` × `round(phys_h / scale)`), output scale + `wp_fractional_scale_v1` + `preferred_buffer_scale`, `xdg_toplevel` / XWayland geometry, `xdg_toplevel_set_suspended()`, and Xresources `Xft.dpi` (for XWayland).
- When `suspended == true`, host suppresses `wl_surface_send_frame_done()` and skips compositing to save GPU/battery power.

### 5.2 `register_swapchain`
Registers (or replaces, or tears down) the zero-copy DMA-BUF (or optional SHM) swapchain for a window or Phase 3 popup.
```json
{
  "type": "register_swapchain",
  "win_id": 1,
  "popup_id": 0,
  "generation": 3,
  "width": 1080,
  "height": 2300,
  "buffer_type": "dmabuf",
  "slots": [
    { "slot": 0, "drm_fourcc": 875708993, "stride": 4352, "offset": 0, "modifier": 0 },
    { "slot": 1, "drm_fourcc": 875708993, "stride": 4352, "offset": 0, "modifier": 0 },
    { "slot": 2, "drm_fourcc": 875708993, "stride": 4352, "offset": 0, "modifier": 0 }
  ],
  "fd_count": 3
}
```
- Target: `popup_id > 0` targets that popup; `popup_id == 0` targets `win_id`.
- `generation`: Monotonically increasing `uint32_t` per target. Any previous swapchain for that target is immediately torn down (all old DMA-BUF FDs and release fences closed).
- `buffer_type`: `"dmabuf"` (default if omitted) or `"shm"` (memfd/ashmem fallback).
- `slots`: Array of `0..4` (`LINUX_WM_MAX_SWAPCHAIN_SLOTS`) slot descriptors.
  - Empty `slots: []` with `fd_count: 0` cleanly unregisters the swapchain (e.g., on `surfaceDestroyed`).
  - Single-plane slots (standard `R8G8B8A8_UNORM`): specify `slot`, `drm_fourcc`, `stride`, `offset`, `modifier` and pass 1 FD per slot in array order.
  - Optional multi-plane slots: a slot may include `"planes": [{"stride": ..., "offset": ...}, ...]` and supply `planes.length` FDs in order (total FDs across all slots MUST equal `fd_count`).

### 5.3 `buffer_release`
Sent from Android's `ASurfaceTransaction_OnBufferRelease` callback when a previously presented slot is released back to the host.
```json
{
  "type": "buffer_release",
  "win_id": 1,
  "popup_id": 0,
  "generation": 3,
  "slot": 1,
  "has_fence": true,
  "fd_count": 1
}
```
- If `has_fence == true`, `fd_count == 1` and the attached FD is the `release_fence_fd`. Host waits on the fence before rendering into `slot` again and closes the FD.
- If `generation` does not match the target's active swapchain generation, host immediately closes any attached fence FD and ignores the stale message.

### 5.4 `focus_window`
```json
{
  "type": "focus_window",
  "win_id": 1,
  "focused": true,
  "fd_count": 0
}
```
- Activates/deactivates the window, updates seat keyboard focus, and synchronizes `zwp_text_input_v3` enter/leave.

### 5.5 `close_window`
```json
{
  "type": "close_window",
  "win_id": 1,
  "fd_count": 0
}
```
- Sends `xdg_toplevel_send_close()` or `wlr_xwayland_surface_close()`.

### 5.6 `dismiss_popup` (Phase 3)
```json
{
  "type": "dismiss_popup",
  "popup_id": 1,
  "fd_count": 0
}
```
- Dismisses an active `xdg_popup` or closes an X11 `override_redirect` popup when dismissed on Android.

### 5.7 `touch_event` (Phase 2)
```json
{
  "type": "touch_event",
  "win_id": 1,
  "popup_id": 0,
  "action": "down",
  "touch_id": 0,
  "x": 120.5,
  "y": 340.0,
  "time_ms": 123456,
  "fd_count": 0
}
```
- `action`: `"down"` | `"motion"` | `"up"` | `"cancel"` | `"frame"`.
- `x`, `y`: logical coordinates relative to the window (or popup if `popup_id > 0`).
- `time_ms`: monotonic ms timestamp (`0` → host uses current monotonic ms).

### 5.8 `pointer_event` (Phase 2)
```json
{
  "type": "pointer_event",
  "win_id": 1,
  "popup_id": 0,
  "action": "motion",
  "x": 120.5,
  "y": 340.0,
  "button": 272,
  "pressed": true,
  "axis": "vertical",
  "axis_value": 15.0,
  "axis_discrete": 1,
  "time_ms": 123456,
  "fd_count": 0
}
```
- `action`: `"enter"` | `"leave"` | `"motion"` | `"button"` | `"axis"` | `"frame"`.
- `button`: Linux evdev button code (`BTN_LEFT = 272`, `BTN_RIGHT = 273`, `BTN_MIDDLE = 274`, `BTN_SIDE = 275`, `BTN_EXTRA = 276`).
- `axis`: `"vertical"` or `"horizontal"`.
- `axis_value`: Wayland `wl_pointer::axis` delta in logical pixels (positive = down / right).
- `axis_discrete`: discrete wheel detents (`int32_t`, `0` if continuous).

### 5.9 `key_event` (Phase 2)
```json
{
  "type": "key_event",
  "win_id": 1,
  "keycode": 30,
  "pressed": true,
  "mods_depressed": 0,
  "mods_latched": 0,
  "mods_locked": 0,
  "group": 0,
  "time_ms": 123456,
  "fd_count": 0
}
```
- `keycode`: Linux `evdev` keycode (`<linux/input-event-codes.h>`).
- `mods_depressed`, `mods_latched`, `mods_locked`, `group`: XKB modifier masks (`LINUX_WM_MOD_*`). If `mods_depressed` is omitted or `< 0`, host updates modifiers automatically via `xkb_state_update_key()`.

### 5.10 `ime_commit` (Phase 2)
```json
{
  "type": "ime_commit",
  "win_id": 1,
  "text": "你好",
  "fd_count": 0
}
```
- Commits UTF-8 text via `zwp_text_input_v3` when active; falls back to XKB/Unicode keysym or clipboard-assisted injection for XWayland / non-`text_input_v3` clients.

### 5.11 `ime_preedit` (Phase 2)
```json
{
  "type": "ime_preedit",
  "win_id": 1,
  "text": "nihao",
  "cursor_begin": 0,
  "cursor_end": 5,
  "fd_count": 0
}
```
- `cursor_begin`, `cursor_end`: UTF-8 byte offsets into `text`. Empty `text` clears preedit.

### 5.12 `ime_delete_surrounding` (Phase 2)
```json
{
  "type": "ime_delete_surrounding",
  "win_id": 1,
  "before_bytes": 3,
  "after_bytes": 0,
  "before_chars": 1,
  "after_chars": 0,
  "fd_count": 0
}
```
- `before_bytes` / `after_bytes`: byte counts for `zwp_text_input_v3.delete_surrounding_text`.
- `before_chars` / `after_chars`: optional Unicode codepoint counts used when falling back to synthetic Backspace/Delete keys on XWayland / non-`text_input_v3` clients (defaults to `before_bytes` / `after_bytes` if omitted).

### 5.13 `clipboard_set` (Phase 2)
```json
{
  "type": "clipboard_set",
  "mime_types": ["text/plain;charset=utf-8", "text/plain"],
  "text": "copied from android",
  "fd_count": 0
}
```
- Installs a host `wlr_data_source` on the seat offering UTF-8 text MIME types (including X11 `UTF8_STRING` / `STRING` / `TEXT` bridged automatically by XWayland).
