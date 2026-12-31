# `robot-wm` v1.0.0 — Foldable Wayland Hardware Host Specification

Version: `2.0` (`robot-wm 1.0.0`)  
Role: Slim 120Hz Wayland hardware host compositor for Motorola Razr Fold (`blanc`) running upstream LineageOS 23.2 (Waydroid `hwcomposer-wayland`) and native Linux Wayland applications.

`robot-wm` intentionally implements **zero** Android shell chrome, gestures, blur, or window animations — Android's own `SurfaceFlinger`, `WindowManagerService`, `WMShell`, and `SystemUI` own 100% of the Android UI and touch gestures. `robot-wm` owns physical dual-DSI display switching, 1:1 Goodix touch routing, zero-copy `linux-dmabuf` presentation, hardware power/volume keys, `systemd-logind` inhibition, OLED DPMS/backlight control, and clean Z-stacking for native Linux Wayland windows.

---

## 1. Razr Fold (`blanc`) 1:1 Physical Display Profiles

`robot-wm` configures `DSI-1` and `DSI-2` at **scale `1.0`** (1:1 physical pixels) so Waydroid `hwcomposer-wayland` and Android `SurfaceFlinger` render natively at full 120Hz panel resolution with exact `ro.sf.lcd_density` and 0.0000 px Goodix touch accuracy.

| Profile | Output | Physical Mode | Transform | Oriented Size (px) | Scale | Cutout (`x,y,w,h` px) | Backlight Sysfs |
|---|---|---|---|---|---|---|---|
| **Folded (Outer 6.67")** | `DSI-1` | `1080x2520 @ 120Hz` | `normal` (`WL_OUTPUT_TRANSFORM_NORMAL`) | `1080 x 2520` | `1.0` | `502,0,76,116` | `/sys/class/backlight/9ac0000.dsi.0` |
| **Unfolded (Inner 8.09")** | `DSI-2` | `2484x2232 @ 120Hz` | `90` (`WL_OUTPUT_TRANSFORM_90`, Left Side Up) | `2232 x 2484` | `1.0` | `2080,0,152,116` | `/sys/class/backlight/9ac3000.dsi.0` |
| **Headless / Generic** | `HEADLESS-1` / `WL-1` | configurable (`1080x2520 @ 120Hz` default) | `normal` | matches output | `1.0` | `0,0,0,0` | none |

- Dual Hall sensors (`SW_LID` `0x00`, `SW_MACHINE_COVER` `0x10`) are monitored via `/dev/input/by-path/platform-gpio-keys-event` (plus libinput `wlr_switch` fallback) with `/etc/blanc-fold.conf` (`FOLD_ACTION`, `UNFOLD_WAKE`, `DEBOUNCE_MS`, `FOLD_SENSOR_MODE`; default `DEBOUNCE_MS=60`, min `20`, reloaded on `SIGHUP` or `mtime` change).
- **Pipelined low-latency fold switch**: On fold transition, target DPMS is resolved once, normalized brightness ratio is carried over and outgoing backlight is blanked, `FOLD_STATE` / `fold_changed` and `xdg_toplevel.configure(new_w, new_h)` are flushed BEFORE the DRM modeset (so Android relayout & first-frame rendering overlap MIPI DSI panel power-on), outputs switch via single atomic `wlr_backend_commit()` (with 2-step fallback ensuring `drm_panel_follower` suspends inactive Goodix touch/OLED), the new output is attached before detaching the old (preventing `outputs_entered == 0`), and the incoming backlight is held dark (`0`) until the first frame matching the target dimensions commits (guarded by a `250 ms` failsafe timeout).

---

## 2. Supported Wayland Protocols

- Core & zero-copy GPU: `wl_compositor` v6, `wl_subcompositor`, `wl_shm`, `zwp_linux_dmabuf_v1` v4, `wp_linux_drm_syncobj_v1`, `wp_viewporter`, `wp_single_pixel_buffer_v1`, `wp_fractional_scale_manager_v1`, `wp_presentation` v2.
- Windows & overlays: `xdg_wm_base` v6, `zxdg_decoration_manager_v1` (server-side borderless), `xdg_activation_v1`, `zwlr_layer_shell_v1` v4, optional XWayland (`--xwayland`).
- Input & clipboard: `wl_seat` (`wl_touch` 1:1 multi-touch with zero edge interception, `wl_keyboard`, `wl_pointer`), `zwp_relative_pointer_manager_v1`, `zwp_pointer_constraints_v1`, `wl_data_device_manager`, `zwp_virtual_keyboard_manager_v1`.
- Power, outputs & capture: `zwp_idle_inhibit_manager_v1`, `ext_idle_notify_v1`, `zwlr_output_management_v1`, `zwlr_output_power_management_v1`, `zxdg_output_manager_v1`, `zwlr_screencopy_manager_v1`, `ext_image_copy_capture_manager_v1`.

---

## 3. Control Socket (`/run/user/1000/robot-wm.sock`)

- **Path**: `$XDG_RUNTIME_DIR/robot-wm.sock` (override via `ROBOT_WM_SOCKET` or `--socket <path>`, permissions `0600`, inode-verified unlink on exit).
- **Framing**: Line-delimited (`\n`, `\r\n` tolerated), max 65536 bytes/line, multi-client concurrent.
- **Dual format (auto-detected per client)**:
  - Lines starting with `{` are parsed as **NDJSON**; that client receives NDJSON replies (`"ok": true|false`) and NDJSON broadcast events (`"event": "..."`).
  - Plain-text lines are parsed as **whitespace-delimited text commands**; that client automatically switches to **plain-text** replies (`OK ...` / `ERR ...` / `FOLD_STATE ...`) and plain-text broadcast events (`FOLD_STATE ...`, `DPMS ...`, `HW_KEY ...`).
  - Clients can explicitly switch event format at any time via `subscribe text` / `subscribe json` (or `{"cmd":"subscribe","format":"text"|"json"}`), which also pushes an immediate `FOLD_STATE` + `DPMS` snapshot.

### 3.1 Plain-Text Protocol (for `hwcomposer-wayland`, scripts & C/C++ daemons)

#### Commands & Replies
| Command | Reply | Description |
|---|---|---|
| `dpms on` | `OK dpms on` | Powers on active DRM output at 120Hz and restores saved backlight brightness |
| `dpms off` | `OK dpms off` | Saves backlight, blanks backlight to `0`, and disables active DRM output (prevents OLED burn-in) |
| `dpms doze` | `OK dpms doze` | Keeps active output enabled at low AoD backlight (`doze_brightness` or ~7% of `max_brightness`, preserving saved `ON` brightness) |
| `get_fold_state` | `FOLD_STATE <folded\|unfolded> <w> <h> <refresh_mHz> <cx>,<cy>,<cw>,<ch> <output> <scale>` | Queries active foldable display geometry and cutout |
| `fold_override auto\|outer\|inner` | `OK fold_override <mode>` | Overrides or restores dual Hall sensor output switching |
| `power_key_mode bridge\|local` | `OK power_key_mode <mode>` | `bridge`: wakes screen if off and delegates power-while-on to Android/bridge; `local` (default until bridge claims): toggles DPMS locally on short press |
| `idle_timeout <seconds>` | `OK idle_timeout <seconds>` | Configures idle DPMS-off timeout (`0` disables; respects `zwp_idle_inhibit_v1`) |
| `display_control android\|local` | `OK display_control <mode>` | Delegates panel DRM switching to Android (`android`, auto-reverts to `local` on disconnect or pinned surface destroy) |
| `display_power <0\|1\|inner\|outer\|DSI-2\|DSI-1> <on\|doze\|off>` | `OK display_power <id> <mode>` | Per-display power control with exclusive `blanc` DPU sequencing & `commit_seq` frame-synced backlight reveal |
| `display_brightness <0\|1\|inner\|outer\|DSI-2\|DSI-1> <0.0..1.0>` | `OK display_brightness <id> <raw>` | Syncs per-panel brightness cleanly for `ON` (`saved_brightness`) and `DOZE` (`doze_brightness`) without breaking reveal-hold or waking `OFF` panels |
| `fold_reveal` | `OK fold_reveal` | Explicitly lifts any active fold-reveal backlight hold |
| `focus_android` | `OK focus_android` | Returns window & input focus to the active Waydroid Android window |
| `subscribe text\|json` | `OK subscribe <fmt>` (followed by current `FOLD_STATE` & `DPMS` events) | Selects broadcast event format for this connection |
| `ping` | `PONG` | Health check |

#### Plain-Text Broadcast Events
```text
FOLD_STATE unfolded 2232 2484 120000 2080,0,152,116 DSI-2 1.00
FOLD_STATE folded 1080 2520 120000 502,0,76,116 DSI-1 1.00
DPMS on power_key
DPMS off bridge
DPMS doze bridge
DISPLAY_POWER 0 inner DSI-2 on
DISPLAY_POWER 1 outer DSI-1 off
HW_KEY power press 116 1823456
HW_KEY volume_up press 115 1823500
```

### 3.2 JSON Protocol (for `robot-linux-bridge` & structured clients)

#### JSON Commands
- `{"cmd":"get_state"}` — Full compositor snapshot (`wayland_display`, `dpms_mode`, `dpms_on`, `power_key_mode`, `idle_timeout_s`, `idle_inhibited`, `fold`, `windows`, `outputs`).
- `{"cmd":"get_fold_state"}` — Returns `{"ok":true,"cmd":"get_fold_state","folded":bool,"state":"folded|unfolded","active_output":"DSI-2","width":2232,"height":2484,"refresh_mhz":120000,"scale":1.0,"transform":"90","cutout":{"x":2080,"y":0,"w":152,"h":116},"hall_lid":false,"hall_cover":false}`.
- `{"cmd":"dpms","mode":"on"|"off"|"doze"}` *(also accepts legacy `{"cmd":"set_dpms","on":true|false}`)*.
- `{"cmd":"set_display_control","mode":"android"|"local"}` *(alias `"display_control"`)* — Switches between local Hall DRM switching and Android Composer per-display power ownership (auto-reverts to `local` on owner disconnect or all `waydroid.display.*` surface destruction).
- `{"cmd":"display_power","display":0|1|"inner"|"outer"|"DSI-2"|"DSI-1","mode":"on"|"doze"|"off"}` — Exclusive per-display power control (display `0`/`inner` = `DSI-2` at scene `(0,0)`, display `1`/`outer` = `DSI-1` at scene `(4096,0)`).
- `{"cmd":"display_brightness","display":0|1|"inner"|"outer"|"DSI-2"|"DSI-1","brightness":0.65}` *(optional integer `"raw"`)* — Updates per-panel target brightness (`saved_brightness` in `ON`, `doze_brightness` in `DOZE`), applying immediately when lit (`ON`/`DOZE`) and deferring sysfs writes while held dark for fold reveal or while `OFF`.
- `{"cmd":"fold_reveal"}` — Explicitly lifts any active fold-reveal backlight hold.
- `{"cmd":"set_fold_override","mode":"auto"|"outer"|"inner"}`.
- `{"cmd":"set_power_key_mode","mode":"bridge"|"local"}`.
- `{"cmd":"set_idle_timeout","seconds":120}`.
- `{"cmd":"focus_window","id":1}` / `{"cmd":"close_window","id":1}` / `{"cmd":"focus_android"}`.
- `{"cmd":"launch_command","command":"/usr/bin/foot"}` *(or `"argv":[...]`)*.
- `{"cmd":"send_key","keycode":116,"pressed":true,"modifiers":0}` *(omitting `"pressed"` sends press+release tap)*.
- `{"cmd":"subscribe","format":"json"|"text"}`.
- `{"cmd":"set_debug_touch","enabled":true}`.
- `{"cmd":"ping"}`.

#### JSON Broadcast Events
- `fold_changed`: `{"event":"fold_changed","folded":false,"state":"unfolded","fold_mode":"auto","active_output":"DSI-2","width":2232,"height":2484,"refresh_mhz":120000,"scale":1.0,"transform":"90","cutout":{"x":2080,"y":0,"w":152,"h":116},"hall_lid":false,"hall_cover":false}`
- `dpms_changed`: `{"event":"dpms_changed","mode":"on"|"off"|"doze","on":true,"reason":"power_key"|"fold"|"unfold"|"idle"|"ipc"|"input"}`
- `display_power_changed`: `{"event":"display_power_changed","id":0,"display":"inner","output":"DSI-2","mode":"on"|"doze"|"off","inner":"on","outer":"off","reason":"ipc"|"fold"|"power_key"|"fallback"}`
- `hw_key`: `{"event":"hw_key","key":"power"|"volume_up"|"volume_down"|"assistant","action":"press"|"release"|"long_press","keycode":116,"timestamp_ms":1823456}`
- `windows_changed`: `{"event":"windows_changed","windows":[{"id":1,"app_id":"Waydroid","title":"Waydroid","pid":1234,"is_android":true,"focused":true,"fullscreen":true}]}`

---

## 4. Window Stacking & Hardware Key Forwarding

- **Multi-window & Dual-Display Pinning**: In dual-display mode (`docs/DUAL_DISPLAY_DESIGN.md`), `app_id="waydroid.display.0"` is permanently pinned to `DSI-2` at scene `(0,0)` (`2232x2484`, Goodix 9966 touch) and `app_id="waydroid.display.1"` is permanently pinned to `DSI-1` at scene `(4096,0)` (`1080x2520`, Goodix 9916P touch). Legacy single-surface `Waydroid` and unpinned native Linux Wayland apps follow whichever DSI panel is currently enabled, with native Linux apps stacked cleanly above Waydroid and returning focus on close or `focus_android`.
- **Hardware keys**:
  - `systemd-logind` block inhibitor (`handle-power-key:handle-suspend-key:handle-lid-switch`) is held for the lifetime of `robot-wm`.
  - `KEY_VOLUMEUP` (`115`), `KEY_VOLUMEDOWN` (`114`), and `KEY_SEARCH`/`KEY_ASSISTANT` are broadcast as `HW_KEY` / `hw_key` AND forwarded via `wl_keyboard` to the focused surface.
  - `KEY_POWER` (`116`) immediately wakes the active OLED if DPMS is `off` or `doze`, broadcasts `HW_KEY` / `hw_key` (including `long_press` at `600ms`), and forwards to `wl_keyboard`. When `power_key_mode` is `bridge`, `robot-linux-bridge` / Android `PowerManagerService` controls sleep/doze/power-menu via `dpms off|doze|on`; when `local` (fallback before bridge connects), short-press toggles DPMS locally.
