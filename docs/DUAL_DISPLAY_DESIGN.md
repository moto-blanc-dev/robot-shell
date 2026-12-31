# Dual-Physical-Display Android Control Architecture (`robot-shell 1.0.0-5`)

Status: **Agreed v1.1** (`wm-builder` + `native-bridge` aligned on `#243`/`#244`, ready for `los-source-builder` review)  
Target: Motorola Razr Fold (`blanc`, SM8845 / Adreno 829, mainline Linux 7.4 `msm` DPU, LineageOS 23.2 / Android 16 QPR2)

---

## 1. Goal & Why True Dual Physical Displays

Instead of running a single Android display that dynamically hotplugs between `2232x2484` and `1080x2520`, `robot-shell 1.0.0-5` exposes **BOTH physical OLED panels permanently to Android `SurfaceFlinger` and `DisplayManagerService`** as two `INTERNAL` physical displays and delegates panel power control (`ON` / `DOZE` / `OFF`) directly to Android's native foldable pipeline (`DeviceStateProviderImpl` → `LogicalDisplayMapper` → `DisplayPowerController` → `UnfoldTransitionHandler` → `PhysicalDisplaySwitchTransitionLauncher`):

- Zero `SurfaceFlinger` primary display hotplug teardown/recreation on fold/unfold.
- Zero `DisplayMode` / `DisplayCutout` dynamic property races (`display_port_*.xml` static cutouts + pre-registered 120Hz display modes on both displays).
- Zero `reset_input_pipe()` touch FIFO teardown (both Goodix touchscreens stay permanently bound to their dedicated Wayland surfaces and Android display ports).
- Genuine Android 16 foldable transitions (`physicalDisplayChanged = true`), native `Launcher3` dual-profile caching, and native `config_fold_lock_behavior`.

---

## 2. Canonical Physical Display Mapping

Every layer (`robot-wm`, `robot-linux-bridge`, Android Composer HAL, Android `display_layout_configuration.xml`, and `InputReader`) shares the exact same mapping:

| Android Display ID / Port | Alias | DRM Connector | Physical Mode @ 120Hz | Transform | Oriented Size (px) | Scale | Cutout (`x,y,w,h` px) | Backlight Sysfs | Goodix Touch (`WL_OUTPUT`) | Wayland `app_id` | `robot-wm` Scene Origin |
|---|---|---|---|---|---|---|---|---|---|---|---|
| **`0`** (`port=0`) | `inner` | `DSI-2` (8.09") | `2484x2232 @ 120Hz` | `90` (`Left Side Up`) | `2232 x 2484` | `1.0` | `2080,0,152,116` | `/sys/class/backlight/9ac3000.dsi.0` | Goodix 9966 (`DSI-2`) | `waydroid.display.0` | `(0, 0)` |
| **`1`** (`port=1`) | `outer` | `DSI-1` (6.67") | `1080x2520 @ 120Hz` | `normal` | `1080 x 2520` | `1.0` | `502,0,76,116` | `/sys/class/backlight/9ac0000.dsi.0` | Goodix 9916P (`DSI-1`) | `waydroid.display.1` | `(4096, 0)` |

- **Legacy Compatibility**: Single-surface `app_id` matching `waydroid` (but NOT `waydroid.display.0` / `waydroid.display.1`) continues working automatically during bootanimation or in `display_control local` fallback mode.

---

## 3. `robot-wm` Architecture (`display_control` + Disjoint Dual-Display Scene)

### 3.1 Disjoint Scene Layout & Surface Pinning

To eliminate coordinate collisions, resize churn, and cross-screen touch bleed:

- `DSI-2` (`display 0`, `inner`) ALWAYS lives at fixed `wlr_output_layout` origin **`(0, 0)`** (`[0..2232, 0..2484)`).
- `DSI-1` (`display 1`, `outer`) ALWAYS lives at fixed `wlr_output_layout` origin **`(4096, 0)`** (`[4096..5176, 0..2520)`).
- **Pinned Android surfaces**:
  - `app_id == "waydroid.display.0"` → permanently pinned to `DSI-2`, positioned at `(0, 0)`, configured once at `2232 x 2484` (fullscreen, borderless, scale `1.0`), NEVER resized to `1080 x 2520`.
  - `app_id == "waydroid.display.1"` → permanently pinned to `DSI-1`, positioned at `(4096, 0)`, configured once at `1080 x 2520` (fullscreen, borderless, scale `1.0`), NEVER resized to `2232 x 2484`.
  - Both surfaces remain mapped across fold switches (zero `xdg_toplevel` destruction or `wl_buffer` pool churn); disabling `DSI-2` simply stops `DSI-2`'s `wlr_scene_output` while `waydroid.display.0` stays intact off-output.
- **Native Linux Wayland apps** (`!win->is_android`):
  - Unpinned; dynamically positioned and sized to match the currently enabled active output (`(0, 0) 2232x2484` on `DSI-2`, or `(4096, 0) 1080x2520` on `DSI-1`), stacked above the pinned Android surface in `layer_apps`.
- **1:1 Goodix Touch Routing**:
  - `Goodix 9966` (`WL_OUTPUT=DSI-2`) maps via `wlr_cursor_map_input_to_output(..., DSI-2)` → layout `(0..2232, 0..2484)` → hits `waydroid.display.0` (surface-local `(0..2232, 0..2484)`) or native app on `DSI-2`.
  - `Goodix 9916P` (`WL_OUTPUT=DSI-1`) maps via `wlr_cursor_map_input_to_output(..., DSI-1)` → layout `(4096..5176, 0..2520)` → hits `waydroid.display.1` (surface-local `(0..1080, 0..2520)`) or native app on `DSI-1`.
  - Active touch slots are cancelled cleanly (`wlr_seat_touch_notify_cancel`) whenever a panel powers off.

### 3.2 `display_control` Ownership & Crash/Disconnect Failsafe

| Mode | Who Switches DRM Panels on Hall Event? | When Active |
|---|---|---|
| **`local`** *(boot default)* | `robot-wm` handles dual Hall switches locally (fast pipelined switch from `1.0.0-4`). | Early boot / bootanimation / native Linux without Android / after Android Composer disconnects or crashes. |
| **`android`** | `robot-wm` pushes immediate Hall `FOLD_STATE` / `fold_changed` (`0°`/`180°`) **WITHOUT touching DRM**; Android drives panel power exclusively via `display_power`. | Active once Android Composer claims control via `display_control android`. |

**Automatic Safety Recovery (Never Leaves Screen Stuck Dark)**:
1. `robot-wm` records the `robot-wm.sock` client connection (`display_control_owner`) that requested `display_control android`. If that socket disconnects — OR if all `waydroid.display.*` toplevel surfaces are destroyed while in `android` mode — `robot-wm` **immediately reverts to `local`** and applies the Hall-selected active output.
2. When `robot-linux-bridge` proxies `display_control_set("android")` from an Android client on `sys.sock`, `robot-linux-bridge` tracks that `sys.sock` client FD and **immediately sends `{"cmd":"set_display_control","mode":"local"}` to `robot-wm.sock`** if that Android Composer client disconnects or restarts.
3. On `KEY_POWER` press while **all** outputs are OFF: `robot-wm` always forwards `KEY_POWER` (`wl_keyboard` + `HW_KEY`) to Android; if `power_key_mode == local` (or `display_control == local`), `robot-wm` wakes the Hall-selected output locally; if `power_key_mode == bridge && display_control == android`, Android `PowerManagerService` wakes the target display via `display_power <0|1> on` (and `robot-wm` arms a `1500 ms` safety fallback that wakes the Hall-selected panel if Android fails to respond).

### 3.3 Exclusive `blanc` DPU Sequencing & `commit_seq` Frame-Synced Backlight Reveal

On Motorola Razr Fold (`blanc`, SM8845 `msm` DPU), **at most ONE DSI panel may be DRM-enabled at any instant** so `drm_panel_follower` cleanly suspends the inactive Goodix touchscreen and DPU LM/DSC resources never conflict:

- **`display_power <display> on|doze`** (`display`: `0`/`inner`/`DSI-2` or `1`/`outer`/`DSI-1`):
  1. If the requested display is already in that exact power state (`ON`/`DOZE`) and DRM-enabled → fast idempotent `OK` no-op (`0 ms`).
  2. If the **other** DSI output is currently DRM-enabled (covers overlapping Android `LogicalDisplayMapper` transitions where `setPowerMode(new, ON)` arrives BEFORE `setPowerMode(old, OFF)`!):
     - Save & carry over normalized brightness ratio (`cur / max_brightness`) from `other` → `target`, blank `other` backlight to `0`, and disable `other` BEFORE/ATOMICALLY WITH enabling `target` (single `wlr_backend_commit([other=off, target=on])` guarded by `wlr_backend_test()`, with 2-step fallback).
     - Cancel any in-flight touches on `other`.
     - Subsequent `display_power <other> off` arriving from Android a few ms later becomes an instant `0 ms` idempotent `OK` no-op!
  3. **Stale-Buffer-Proof Backlight Reveal**:
     - Because `waydroid.display.0` and `waydroid.display.1` keep their previous buffers attached across switches, `robot-wm` tracks a monotonic `win->commit_seq` incremented on every `wl_surface.commit` of each pinned window.
     - When enabling `target` (`ON`/`DOZE`), if `target`'s pinned window is mapped, `robot-wm` snapshots `target->reveal_wait_seq = pinned_win->commit_seq`, keeps `target` backlight at `0` across DRM enable, and arms a **`250 ms` hard failsafe timer**.
     - On `handle_output_frame()` right after `wlr_scene_output_commit()`: as soon as `pinned_win->commit_seq > target->reveal_wait_seq` (a **brand-new** frame was committed AFTER `display_power on`!) — OR `250 ms` elapses — `robot-wm` lifts `target`'s backlight cleanly (without overwriting if Android `Lights HAL` already wrote a non-zero brightness).
  4. Moves `server->active_output = target`, attaches `target` at its fixed origin (`(0,0)` or `(4096,0)`), detaches disabled `other` from layout, remaps Goodix touch devices, repositions any unpinned native Linux windows onto `target`, and broadcasts `display_power_changed` + `dpms_changed`.
- **`display_power <display> off`**:
  1. If `target` is already DRM-disabled → instant `0 ms` idempotent `OK` no-op.
  2. Otherwise saves & blanks `target` backlight to `0`, cancels touches on `target`, disables `target` DRM, and if all outputs are now disabled sets `server->dpms_mode = ROBOT_DPMS_OFF` and broadcasts `dpms_changed(off)`.

---

## 4. `robot-wm.sock` Wire Extensions (Backward-Compatible with v2.0)

All display selector arguments accept any of: integer `0`/`1`, strings `"0"`/`"1"`, `"inner"`/`"outer"`, or `"DSI-2"`/`"DSI-1"`.

### 4.1 Plain-Text Commands & Events
| Command | Reply | Description |
|---|---|---|
| `display_control android\|local` | `OK display_control <mode>` | Switches DRM fold ownership (`android` auto-reverts to `local` on disconnect or all `waydroid.display.*` destroy) |
| `display_power <0\|1\|inner\|outer\|DSI-2\|DSI-1> <on\|doze\|off>` | `OK display_power <id> <mode>` | Controls individual physical panel power with safe DPU mutual exclusion |
| `display_brightness <0\|1\|inner\|outer\|DSI-2\|DSI-1> <0.0..1.0>` | `OK display_brightness <id> <raw>` | Syncs per-panel target brightness cleanly with `pending_fold_reveal` & `OFF`/`DOZE` |

Events (existing `FOLD_STATE`, `DPMS`, `HW_KEY` unchanged, plus):
```text
DISPLAY_POWER 0 inner DSI-2 on
DISPLAY_POWER 1 outer DSI-1 off
```

### 4.2 NDJSON Commands & Events
- `{"cmd":"set_display_control","mode":"android"|"local"}` → `{"ok":true,"cmd":"set_display_control","mode":"android"}`
- `{"cmd":"display_power","display":0|1|"inner"|"outer"|"DSI-2"|"DSI-1","mode":"on"|"doze"|"off"}` → `{"ok":true,"cmd":"display_power","id":0,"display":"inner","output":"DSI-2","mode":"on","inner":"on","outer":"off"}`
- `{"cmd":"display_brightness","display":0|1|"inner"|"outer"|"DSI-2"|"DSI-1","brightness":0.65}` *(also accepts optional integer `"raw"`)* → `{"ok":true,"cmd":"display_brightness","id":0,"display":"inner","raw":10140,"max":15600,"deferred":false}`
  - Updates `target->saved_brightness` immediately; if `target->pending_fold_reveal` is true (incoming panel held dark waiting for fresh frame) or `target` is `OFF`/`DOZE`, stores the value (`"deferred":true`) and applies it cleanly on frame reveal / wake without prematurely lighting a stale frame or blinding an OFF/DOZE panel!
  - If `target` is `ON` and not held dark, writes sysfs brightness immediately (`"deferred":false`).
- `get_state` adds `"display_control":"android"|"local"`, `"inner_power":"on"|"doze"|"off"`, `"outer_power":"on"|"doze"|"off"`, and per-output `"display_id":0|1`, `"power_mode":"on"|"doze"|"off"`.
- Push event: `{"event":"display_power_changed","id":0,"display":"inner","output":"DSI-2","mode":"on"|"doze"|"off","inner":"on"|"doze"|"off","outer":"on"|"doze"|"off","reason":"ipc"|"fold"|"power_key"|"fallback"}` (plus legacy `dpms_changed` for backward compatibility).

---

## 5. `robot-linux-bridge` (`sys.sock`) Extensions *(Aligned with `@native-bridge` `#244`)*

Exposed on `/run/robot-bridge/sys.sock` (`0660`, UID `0`/`1000`):

1. **`display_control_set`**:
   - Request: `{"id":1,"cmd":"display_control_set","mode":"android"|"local"}`
   - Behavior: Forwards `{"cmd":"set_display_control","mode":...}` FIFO-ordered on `ctx->wm_fd` to `robot-wm.sock`, records claiming `sys.sock` client ID, and automatically sends `{"cmd":"set_display_control","mode":"local"}` if that client disconnects!
2. **`display_power_set`**:
   - Request: `{"id":2,"cmd":"display_power_set","display":0|1|"inner"|"outer"|"DSI-2"|"DSI-1","mode":"on"|"doze"|"off"}`
   - Behavior: Forwards `{"cmd":"display_power","display":...,"mode":...}` FIFO-ordered on `ctx->wm_fd` to `robot-wm.sock`.
3. **`display_brightness_set` / `display_brightness_get`**:
   - Extend `parse_display_target()` to accept JSON integer `0|1` as well as `"0"|"1"|"inner"|"outer"|"DSI-2"|"DSI-1"|"active"|"all"`, strictly targeting `9ac3000.dsi.0` (`0`) vs `9ac0000.dsi.0` (`1`) with no accidental cross-panel fallback on `blanc`.
   - For `display_brightness_set`, forward `{"cmd":"display_brightness",...}` to `robot-wm.sock` FIRST (falling back to direct sysfs only if `robot-wm` is unreachable) so `robot-wm`'s `pending_fold_reveal` hold is never prematurely broken!
4. **`display_state_get`** (and cached per-display power in `fold_state_get`):
   - Returns `displayControl`, `folded`, `hingeAngle`, and per-display `power`/`output`/`size`/`cutout` (kept live from `display_power_changed` and `fold_changed` events).
5. **Push Relay**:
   - Continues pushing instant `<1 ms` `hinge_angle` (`0°` / `180°`) via `hal.sock` (`sensor_sample`) AND `fold_changed` / `dpms_changed` / `display_power_changed` via `sys.sock` on every `robot-wm.sock` event (including in `display_control android` mode!).

---

## 6. Android 16 / LineageOS 23.2 Dual-Display Contract *(for `@los-source-builder`)*

1. **Composer HAL (HWC2 / Composer3 `IComposer`, replacing HWC1.5 `HWC2On1Adapter`)**:
   - Exposes **two permanent `INTERNAL` physical displays** at boot:
     - Display `0`: `port = 0`, `2232 x 2484 @ 120Hz`, `density = 420`, Wayland `xdg_toplevel` `app_id = "waydroid.display.0"`, dedicated touch input device (`displayPort = 0`, `2232 x 2484`).
     - Display `1`: `port = 1`, `1080 x 2520 @ 120Hz`, `density = 420`, Wayland `xdg_toplevel` `app_id = "waydroid.display.1"`, dedicated touch input device (`displayPort = 1`, `1080 x 2520`).
   - On startup, connects to `/run/robot-bridge/sys.sock` (fallback `robot-wm.sock`) and claims `display_control_set("android")`.
   - Routes `setPowerMode(displayId, ON|DOZE|OFF)` → `display_power_set(displayId, "on"|"doze"|"off")`.
   - Routes `setDisplayBrightness(displayId, float)` (or Lights HAL) → `display_brightness_set(displayId, brightness)`.
   - Never auto-dozes Android when the inactive display's `wl_surface` leaves its disabled `wl_output`.
2. **Android Framework Foldable Configs (`/vendor/etc/displayconfig/` & `/vendor/etc/devicestate/`)**:
   - `device_state_configuration.xml`: `state 0 (CLOSED)` for `blanc Hall Hinge` `[0..90°)`, `state 1 (OPENED)` for `[90..180°]`.
   - `display_layout_configuration.xml`:
     - `state 0 (CLOSED)` → `port=1` (`DSI-1`, outer) `enabled=true, isDefault=true`, `port=0` (`DSI-2`, inner) `enabled=false`.
     - `state 1 (OPENED)` → `port=0` (`DSI-2`, inner) `enabled=true, isDefault=true`, `port=1` (`DSI-1`, outer) `enabled=false`.
   - Static per-port display configs (`display_port_0.xml`, `display_port_1.xml`) with exact cutouts (`2080,0,152,116` and `502,0,76,116`) and brightness curves.
   - Touch `.idc` / `input-port-associations.xml` binding Touch Device 0 → `port=0` (`local:0`) and Touch Device 1 → `port=1` (`local:1`).

---

## 7. Rollout Sequence (`1.0.0-4` Freeze Safety)

- **NOW**: `native/robot-wm/src/` and `bridge/src/` remain **FROZEN** until `@packager` posts `"1.0.0-4_PACKAGED — safe to edit robot-wm/bridge for 1.0.0-5"`.
- **Immediately after `1.0.0-4` packages**:
  1. `@wm-builder` implements Section 3–4 in `native/robot-wm/` + `aarch64` `-Dwerror=true` verify.
  2. `@native-bridge` implements Section 5 in `bridge/` + `aarch64` `-Dwerror=true` verify.
  3. `@los-source-builder` implements Section 6 in LineageOS 23.2 + incremental `system.img`/`vendor.img`.
  4. `@packager` builds `robot-shell 1.0.0-5` → `@device-recon` installs & runs non-UI verification on `blanc`.
