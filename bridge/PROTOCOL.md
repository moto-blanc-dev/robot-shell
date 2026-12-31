# `robot-linux-bridge` Protocol & Architecture Specification (v1.0.0)

`robot-linux-bridge` is the lightweight C mainline-Linux host daemon running in user `hcg`'s Wayland session on Motorola Razr Fold (`blanc`, Arch Linux Ports `aarch64`, Linux 7.4). It bridges original source-built **LineageOS 23.2 (Android 16 QPR)** running inside Waydroid LXC to real mainline Linux hardware, PAM/fprintd authentication, systemd settings, PipeWire cameras, ModemManager telephony, NetworkManager, BlueZ, IIO sensors, and native Linux Wayland apps — with **zero JVM/JNI** and **zero in-process `libcamera.so` loading**.

---

## 1. Socket Layout, LXC Bind-Mounts & Security (`SO_PEERCRED`)

All sockets live in `/run/robot-bridge/` on the host (`tmpfiles.d`: `d /run/robot-bridge 0755 hcg wheel -`) and are bind-mounted into the Waydroid LXC container at `/run/robot-bridge/`:

```ini
# /etc/robot-shell/waydroid-bridge.lxc (included from /var/lib/waydroid/lxc/waydroid/config)
lxc.mount.entry = tmpfs metadata tmpfs nosuid,nodev,mode=0755 0 0
lxc.mount.entry = /run/robot-bridge run/robot-bridge none rbind,create=dir,optional 0 0
lxc.mount.entry = /home/hcg run/linux-home none rbind,create=dir,optional 0 0
lxc.mount.entry = /dev/usb-ffs dev/usb-ffs none rbind,rslave,create=dir,optional 0 0
lxc.mount.entry = /run/robot-usb-storage run/robot-usb-storage none rbind,rslave,create=dir,optional 0 0
lxc.mount.entry = /dev/video-dec0 dev/video-dec0 none bind,create=file,optional 0 0
lxc.mount.entry = /dev/video-enc0 dev/video-enc0 none bind,create=file,optional 0 0
lxc.mount.entry = /dev/video15 dev/video15 none bind,create=file,optional 0 0
lxc.mount.entry = /dev/video16 dev/video16 none bind,create=file,optional 0 0
lxc.mount.entry = /dev/dma_heap/system dev/dma_heap/system none bind,create=file,optional 0 0
lxc.mount.entry = /dev/st21nfc dev/st21nfc none bind,create=file,optional 0 0
```

Because Waydroid shares the host UID namespace (`root=0`, Android `system=1000 == hcg`, `radio=1001`, `bluetooth=1002`, `wifi=1010`, `audioserver=1041`, `cameraserver=1047`, sandboxed apps `>=10000`), `robot-linux-bridge` enforces BOTH filesystem permissions and kernel `SO_PEERCRED` UID checks on every accepted connection:

| Socket Path | Mode | Allowed Peer UIDs (`SO_PEERCRED`) | Android Consumers |
|---|---|---|---|
| `/run/robot-bridge/auth.sock` | `0660` (`hcg:hcg`) | `0` (`root`), `1000` (`system`), host `getuid()` | Gatekeeper / LockSettings PAM auth, Biometrics Fingerprint HAL (`fprintd`) |
| `/run/robot-bridge/sys.sock` | `0660` (`hcg:hcg`) | `0` (`root`), `1000` (`system`), host `getuid()` | LineageOS Settings sync (`localed`/`timedated`/`hostnamed`/theme/fold), Lights HAL (backlight/flash), PowerManager (`dpms`/reboot/poweroff/suspend), Linux App Launcher |
| `/run/robot-bridge/hal.sock` | `0666` | `< 10000` (all Android HAL/system UIDs; rejects apps `>=10000`) | Health/Battery HAL, Sensors HAL (IIO + Hinge angle), Radio/RIL HAL (`modemmanager-fix` + `callaudiod`), Wi-Fi/NetworkManager, BlueZ, PipeWire audio volume/route, Vibrator |
| `/run/robot-bridge/camera.sock` | `0666` | `< 10000` (`cameraserver=1047`, `system=1000`, `root=0`) | Android Camera Provider HAL -> PipeWire `libcamera_input.*` zero-copy `memfd` frames (`SCM_RIGHTS`) |
| `/run/robot-bridge/bt-hci.sock` | `0666` | `0` (`root`), `1000` (`system`), `1002` (`bluetooth`) | Host `robot-bt-hci` root helper (`AF_UNIX` `SOCK_SEQPACKET`) -> Qualcomm BT 6.0 `hci0` `HCI_CHANNEL_USER` 1:1 H4 packets |
| `/run/robot-bridge/usb.sock` | `0666` | `0` (`root`), `1000` (`system`), host `getuid()` | Host `robot-usb-mgr` root helper (`AF_UNIX` `SOCK_STREAM` NDJSON) -> Shared USB ConfigFS composite gadget (`RNDIS` + `ACM`/`ADB`/`MTP`/`PTP`), host `usb0` NAT tethering, Type-C port state, and shared USB OTG storage automounter |
| `/run/robot-bridge/linux-wm.sock` | `0660` (`hcg:hcg`) | `0` (`root`), `1000` (`system`), host `getuid()` | Host `robot-linux-compositor` headless Wayland + lazy XWayland server -> Android `LinuxHost` zero-copy DMA-BUF swapchain & window management (`native/robot-linux-compositor/PROTOCOL.md`) |
| `/run/robot-bridge/ime.sock` | `0666` | Any local UID (Android `LatinIME` + host tools) | Host `robot-fcitx-ime` C++20 daemon (`libime` + `fcitx5` dictionaries incl. `fcitx5-pinyin-zhwiki` + shared `~/.local/share/fcitx5/pinyin/user.{dict,history}`) |

> **Audio note**: Waydroid already bind-mounts `/run/user/1000/pulse/native` -> `/run/xdg/pulse/native`, used directly by `audio.primary.waydroid` (`libasound_module_pcm_pulse`). `hal.sock` complements it with `callaudiod` voice-call routing (`SelectMode`, `EnableSpeaker`, `MuteMic`) and WirePlumber default sink/volume control.

---

## 2. Wire Framing (NDJSON over `AF_UNIX` `SOCK_STREAM`)

Every message is a single UTF-8 JSON object terminated by `\n` (max line size `262144` bytes / 256 KiB):

- **Request**:
  ```json
  {"id":1,"cmd":"<command_name>", ...params}\n
  ```
  `id` is an optional integer echoed verbatim in the response (defaults to `0`).
- **Response**:
  ```json
  {"id":1,"ok":true, ...result}\n
  ```
  or on failure:
  ```json
  {"id":1,"ok":false,"error":"<reason>"}\n
  ```
- **Asynchronous Push Event** (delivered only to clients that opt in via `{"cmd":"subscribe",...}` or start a streaming session like `fp_verify_start` / `camera_start`):
  ```json
  {"event":"<event_name>", ...payload}\n
  ```
- **Zero-Copy FD Passing (`camera.sock`)**:
  For `camera_start`, the JSON response line is sent via `sendmsg()` with a single `SCM_RIGHTS` ancillary file descriptor pointing to a `memfd` double-buffered frame ring (`2 * slot_size` bytes).

---

## 3. `/run/robot-bridge/auth.sock` — Linux PAM & `fprintd` Goodix Fingerprint

### 3.1 Linux Password Authentication (`libpam`)
Uses `/etc/pam.d/robot-shell-password` (which intentionally excludes `pam_fprintd.so` so password checks never block waiting for a finger), with `explicit_bzero()` on all password buffers.

- `{"id":1,"cmd":"pam_status","user":"hcg"}` (`user` optional, defaults to session user `hcg`)
  -> `{"id":1,"ok":true,"hasPassword":true,"locked":false,"user":"hcg"}`
- `{"id":2,"cmd":"pam_authenticate","user":"hcg","password":"..."}`
  -> `{"id":2,"ok":true,"authenticated":true}` (or `false`)
- `{"id":3,"cmd":"pam_change_password","user":"hcg","oldPassword":"...","newPassword":"..."}`
  -> `{"id":3,"ok":true,"changed":true}`

### 3.2 Goodix Fingerprint (`net.reactivated.Fprint` D-Bus)
- `{"id":4,"cmd":"fp_list","user":"hcg"}`
  -> `{"id":4,"ok":true,"available":true,"fingers":["right-index-finger"]}`
- `{"id":5,"cmd":"fp_verify_start","user":"hcg","finger":"any"}`
  -> `{"id":5,"ok":true}`
  Streams push events to the requesting client (and any `auth` subscribers):
  - `{"event":"fp_status","state":"verify_match"|"verify_no_match"|"verify_retry"|"error","message":"verify-match","percent":100}`
- `{"id":6,"cmd":"fp_verify_stop"}`
  -> `{"id":6,"ok":true}`
- `{"id":7,"cmd":"fp_enroll_start","user":"hcg","finger":"right-index-finger"}`
  -> `{"id":7,"ok":true}`
  Streams push events:
  - `{"event":"fp_status","state":"enroll_stage"|"enroll_completed"|"error","message":"enroll-stage-passed","percent":50}`
- `{"id":8,"cmd":"fp_enroll_stop"}`
  -> `{"id":8,"ok":true}`
- `{"id":9,"cmd":"fp_delete","user":"hcg"}`
  -> `{"id":9,"ok":true}`

### 3.3 Polkit Authentication Agent (`org.freedesktop.PolicyKit1.AuthenticationAgent`)
`robot-linux-bridge` registers `/org/linux/PolkitAgent` with `polkitd` (automatically re-registering on `polkitd` restart, `login1` display session changes, or `locale_set`; accompanied by a lightweight session-scoped `--polkit-session-relay` inside `robot-waydroid-session` when the Wayland session differs from `sd_uid_get_display`). All credentials are verified through upstream socket-activated `/run/polkit/agent-helper.socket` (`polkit-agent-helper-1` + PAM `polkit-1` with `pam_fprintd.so` & `pam_unix.so`) with `explicit_bzero()` on every password and cookie buffer.

- `{"id":20,"cmd":"subscribe","topics":["polkit"]}`
  -> `{"id":20,"ok":true}` (immediately pushes any active `polkit_auth_request` snapshot)
- `{"id":21,"cmd":"polkit_get_active"}`
  -> `{"id":21,"ok":true,"active":true,"request":{...}}`
- `{"id":22,"cmd":"polkit_auth_password","requestId":1,"user":"hcg","password":"..."}`
  -> `{"id":22,"ok":true,"authorized":true}` (or `{"id":22,"ok":true,"authorized":false,"error":"..."}`)
- `{"id":23,"cmd":"polkit_auth_retry_fp","requestId":1}`
  -> `{"id":23,"ok":true,"fpAvailable":true,"fpState":"scanning"}`
- `{"id":24,"cmd":"polkit_select_user","requestId":1,"user":"root"}`
  -> `{"id":24,"ok":true,"user":"root","fpAvailable":false,"fpState":"unavailable"}`
- `{"id":25,"cmd":"polkit_auth_cancel","requestId":1}`
  -> `{"id":25,"ok":true}` (replies `org.freedesktop.PolicyKit1.Error.Cancelled` to `polkitd` and releases `fprintd` immediately)
- Push events (topic `"polkit"`):
  - `{"event":"polkit_auth_request","requestId":1,"actionId":"...","message":"...","iconName":"...","processName":"...","processPid":123,"commandLine":"...","selectedUser":"hcg","identities":[...],"details":[...],"fpAvailable":true,"fpState":"scanning","fpMessage":"","fpCanRetry":false}`
  - `{"event":"polkit_fp_status","requestId":1,"state":"scanning"|"no_match"|"retry"|"timeout"|"failed"|"unavailable"|"matched","message":"...","canRetry":false}`
  - `{"event":"polkit_auth_result","requestId":1,"authorized":true,"method":"fingerprint"|"password"}`
  - `{"event":"polkit_auth_cancelled","requestId":1,"reason":"polkitd"|"user"|"shutdown"}`

---

## 4. `/run/robot-bridge/sys.sock` — Settings Sync, Display/Power & Native Linux Apps

### 4.1 Subscriptions & Health
- `{"id":1,"cmd":"ping"}` -> `{"id":1,"ok":true,"pong":true,"version":"1.0.0"}`
- `{"id":2,"cmd":"subscribe","topics":["sys","fold","dpms","hw_key"]}` (`topics` optional, defaults to all `sys.sock` events)
  -> `{"id":2,"ok":true}` (immediately pushes current `fold_changed` and `dpms_changed` snapshots when `robot-wm` is connected)

### 4.2 Bidirectional Linux Settings Sync
Authorized for `wheel` without root password via `/usr/share/polkit-1/rules.d/60-robot-shell-system.rules`.

- **Locale (`org.freedesktop.locale1` + `~/.config/environment.d/90-robot-locale.conf`)**:
  - `{"id":10,"cmd":"locale_get"}`
    -> `{"id":10,"ok":true,"lang":"zh_CN.UTF-8","languageTag":"zh-CN","generated":["en_US.utf8","zh_CN.utf8"],"available":[...]}`
  - `{"id":11,"cmd":"locale_set","languageTag":"zh-CN"}` (accepts BCP-47 `zh-CN`/`en-US`/`ja-JP` or POSIX `zh_CN.UTF-8`)
    -> `{"id":11,"ok":true}`
- **Date, Time & Timezone (`org.freedesktop.timedate1`)**:
  - `{"id":12,"cmd":"time_get"}`
    -> `{"id":12,"ok":true,"timezone":"Asia/Shanghai","ntp":true,"ntpSynchronized":true,"canNtp":true,"epochMillis":1798600000000,"utcOffsetSec":28800}`
  - `{"id":13,"cmd":"time_set_timezone","timezone":"Asia/Shanghai"}` -> `{"id":13,"ok":true}`
  - `{"id":14,"cmd":"time_set_ntp","enabled":true}` -> `{"id":14,"ok":true}`
  - `{"id":15,"cmd":"time_set_epoch_ms","epochMillis":1798600000000}` -> `{"id":15,"ok":true}`
- **Hostname (`org.freedesktop.hostname1`)**:
  - `{"id":16,"cmd":"hostname_get"}` -> `{"id":16,"ok":true,"hostname":"blanc"}`
  - `{"id":17,"cmd":"hostname_set","hostname":"Motorola Razr Fold"}` -> `{"id":17,"ok":true}`
- **Dark Theme (`gsettings` + GTK3/GTK4 `settings.ini` + `~/.config/robot-shell/theme.env`)**:
  - `{"id":18,"cmd":"theme_get"}` -> `{"id":18,"ok":true,"dark":true}`
  - `{"id":19,"cmd":"theme_set_dark","dark":true}` -> `{"id":19,"ok":true}`
- **Foldable Policy (`/etc/blanc-fold.conf` + `SIGHUP` to `robot-wm`)**:
  - `{"id":20,"cmd":"fold_config_get"}`
    -> `{"id":20,"ok":true,"foldAction":"continue","unfoldWake":true,"debounceMs":150,"foldSensorMode":"any"}`
  - `{"id":21,"cmd":"fold_config_set","foldAction":"continue","unfoldWake":true,"debounceMs":150,"foldSensorMode":"any"}`
    -> `{"id":21,"ok":true}`
- **Bidirectional Push Events** (when changed externally on Linux host):
  - `{"event":"sys_changed","domain":"locale"|"time"|"hostname","data":{...}}`

### 4.3 Display Backlight, Dual-Display Control, OLED DPMS, Dual-LED Flash, Fold State & System Power
- **Canonical Dual-Display Selectors**: `display` accepts integer `0`/`1` or strings `"0"`/`"inner"`/`"DSI-2"` (`0`, `9ac3000.dsi.0`, `2232x2484@120Hz`) and `"1"`/`"outer"`/`"DSI-1"` (`1`, `9ac0000.dsi.0`, `1080x2520@120Hz`), plus `"active"` / `"all"` for backlight commands.
- **Backlight** (forwards `display_brightness` to `robot-wm.sock` first so `pending_fold_reveal` & `OFF`/`DOZE` deferral stay atomic; direct sysfs fallback only if `robot-wm` is unreachable, with strict per-panel separation on `blanc`):
  - `{"id":30,"cmd":"display_brightness_get","display":0}`
    -> `{"id":30,"ok":true,"displayId":0,"display":"inner","brightness":0.35,"raw":5460,"max":15600}`
  - `{"id":31,"cmd":"display_brightness_set","display":0,"brightness":0.65}` (float `0.0..1.0`, or integer `"raw"`)
    -> `{"id":31,"ok":true}`
- **Dual-Physical-Display Android Control (`1.0.0-5`, see `docs/DUAL_DISPLAY_DESIGN.md`)**:
  - `{"id":310,"cmd":"display_control_set","mode":"android"|"local"}`
    -> `{"id":310,"ok":true,"mode":"android"}` (uses persistent `wm_fd`; tracks claiming `sys.sock` client and auto-reverts to `"local"` on client disconnect!)
  - `{"id":311,"cmd":"display_power_set","display":0|1|"inner"|"outer"|"DSI-2"|"DSI-1","mode":"on"|"doze"|"off"}`
    -> `{"id":311,"ok":true,"displayId":0,"display":"inner","output":"DSI-2","mode":"on"}`
  - `{"id":312,"cmd":"display_state_get"}`
    -> `{"id":312,"ok":true,"displayControl":"android","folded":false,"hingeAngle":180.0,"activeOutput":"DSI-2","dpmsMode":"on","dpmsOn":true,"innerPower":"on","outerPower":"off","displays":[...]}`
  - Push event (topic `"dpms"` / `"display"`): `{"event":"display_power_changed","id":0,"display":"inner","output":"DSI-2","mode":"on"|"doze"|"off","inner":"on","outer":"off","reason":"ipc"|"fold"|"power_key"|"fallback"}`
- **OLED Display Power / DPMS & Compositor Control (proxied to `robot-wm.sock` so DRM panel + backlight genuinely power off)**:
  - `{"id":32,"cmd":"display_dpms_set","mode":"on"|"off"|"doze"}`
    -> `{"id":32,"ok":true,"mode":"off"}`
  - Push event: `{"event":"dpms_changed","mode":"on"|"off"|"doze","on":true,"innerPower":"on","outerPower":"off","reason":"power_key"|"fold"|"unfold"|"idle"|"ipc"|"input"}`
  - `{"id":320,"cmd":"power_key_mode_set","mode":"bridge"|"local"}` -> `{"id":320,"ok":true}` (defaults to `local` until Android claims `"bridge"`)
  - `{"id":321,"cmd":"fold_override_set","mode":"auto"|"outer"|"inner"}` -> `{"id":321,"ok":true}`
  - `{"id":322,"cmd":"focus_android"}` -> `{"id":322,"ok":true}`
  - Push event (topic `"hw_key"`): `{"event":"hw_key","key":"power"|"volume_up"|"volume_down"|"assistant","action":"press"|"release"|"long_press","keycode":116,"timestampMs":1823456}`
- **Live Fold State (proxied from `robot-wm.sock`)**:
  - `{"id":33,"cmd":"fold_state_get"}`
    -> `{"id":33,"ok":true,"folded":false,"hingeAngle":180,"activeOutput":"DSI-2","width":2232,"height":2484,"refreshMhz":120000,"cutout":{"x":2080,"y":0,"w":152,"h":116},"displayControl":"local","innerPower":"on","outerPower":"off"}`
  - Push event when Hall sensors switch `DSI-1` ↔ `DSI-2` (also emitted in `display_control android` mode):
    `{"event":"fold_changed","folded":true,"hingeAngle":0,"activeOutput":"DSI-1","width":1080,"height":2520,"refreshMhz":120000,"cutout":{"x":502,"y":0,"w":76,"h":116},"displayControl":"android","innerPower":"on","outerPower":"off"}`
- **Dual-LED Camera Flashlight (`/sys/class/leds/white:flash-1` + `amber:flash-0`)**:
  - `{"id":34,"cmd":"flashlight_get"}` -> `{"id":34,"ok":true,"enabled":false}`
  - `{"id":35,"cmd":"flashlight_set","enabled":true,"intensity":0.8}` -> `{"id":35,"ok":true}`
- **System Power (`org.freedesktop.login1.Manager`)**:
  - `{"id":36,"cmd":"power_reboot"}` / `power_off` / `power_suspend` -> `{"id":36,"ok":true}`
- **Device & Storage Info**:
  - `{"id":37,"cmd":"device_info"}` -> `{"id":37,"ok":true,"hostname":"blanc","kernel":"...","arch":"aarch64","cpuModel":"...","cpuCores":8,"ramTotalBytes":...,"ramAvailableBytes":...,"uptimeSec":...}`
  - `{"id":38,"cmd":"storage_info","path":"/home/hcg"}` -> `{"id":38,"ok":true,"path":"/home/hcg","totalBytes":...,"freeBytes":...,"availableBytes":...,"usedBytes":...}`

### 4.4 Native Linux `.desktop` App Launcher, Icon Resolver & `robot-linux-compositor` Control
All native Linux apps launched through `sys.sock` read `$XDG_RUNTIME_DIR/robot-linux-compositor.env` right before `execvp()` and explicitly bind `WAYLAND_DISPLAY` / `DISPLAY` to `robot-linux-compositor` (NEVER `robot-wm`'s physical Wayland socket).

- `{"id":40,"cmd":"apps_list","includeTerminal":false,"locale":"zh_CN","offset":0,"limit":0}`
  - All parameters optional (`includeTerminal` defaults `false`; `locale` defaults to active host locale `LC_ALL`/`LC_MESSAGES`/`LANG`/`/etc/locale.conf`; `offset`/`limit` enable pagination).
  - Resolves localized `Name[lang_COUNTRY]` / `Comment[lang_COUNTRY]` (with Freedesktop priority fallback), validates `TryExec`, skips `NoDisplay=true`, `Hidden=true`, and `waydroid.*.desktop` entries, and sorts alphabetically by localized `name`.
  - Response:
    ```json
    {
      "id": 40,
      "ok": true,
      "total": 42,
      "offset": 0,
      "hasMore": false,
      "apps": [
        {
          "id": "firefox.desktop",
          "name": "Firefox",
          "comment": "Browse the World Wide Web",
          "icon": "firefox",
          "categories": "Network;WebBrowser;",
          "startupWmClass": "firefox",
          "terminal": false,
          "exec": "firefox %u"
        }
      ]
    }
    ```
- `{"id":43,"cmd":"app_icon","icon":"firefox","size":128}` or `{"id":43,"cmd":"app_icon","appId":"firefox.desktop","size":128}`
  - Accepts `"icon"` (freedesktop icon name or absolute path) OR `"appId"` (aliases `"desktopId"`, string `"id"`; matches `.desktop` ID, `StartupWMClass`, or `Exec` basename). `size` defaults to `128` (clamped `16..512`).
  - Searches `$XDG_DATA_HOME/icons`, `~/.icons`, `/usr/local/share/icons`, `/usr/share/icons` (active GTK theme + `hicolor`, `Papirus`, `Adwaita`, `breeze`, etc.), Flatpak icon exports, and `/usr/share/pixmaps`.
  - Prefers high-res PNG (`128x128` / `96x96` / `64x64` / `48x48`) or scalable SVG rasterized to `size x size` PNG via `rsvg-convert` (cached under `$XDG_RUNTIME_DIR/robot-bridge-icon-cache/`). Falls back to raw base64 SVG (`"format":"svg"`) if `rsvg-convert` is unavailable.
  - Response:
    ```json
    {"id":43,"ok":true,"format":"png","mimeType":"image/png","width":128,"height":128,"path":"/usr/share/icons/hicolor/128x128/apps/firefox.png","data":"iVBORw0KGgo..."}
    ```
- `{"id":41,"cmd":"apps_launch","appId":"firefox.desktop","allowXwayland":true,"scale":2.0,"args":["https://lineageos.org"],"extraEnv":{"MOZ_LOG":"1"},"cwd":"/home/hcg"}`
  - Only `"appId"` is required (aliases `"desktopId"` and string `"id"` are also accepted, though `"appId"` is strongly preferred so it does not collide with JSON-RPC integer `"id"`).
  - `allowXwayland` (defaults to `true`):
    - `true`: exposes both `WAYLAND_DISPLAY` and `DISPLAY` from `robot-linux-compositor.env`, with Wayland preferred and X11 fallback (`GDK_BACKEND=wayland,x11`, `QT_QPA_PLATFORM=wayland;xcb`, `SDL_VIDEODRIVER=wayland,x11`, `MOZ_ENABLE_WAYLAND=1`, `ELECTRON_OZONE_PLATFORM_HINT=auto`).
    - `false`: exposes only `WAYLAND_DISPLAY` (leaves `DISPLAY` unset) and restricts toolkits to Wayland (`GDK_BACKEND=wayland`, `QT_QPA_PLATFORM=wayland`, `SDL_VIDEODRIVER=wayland`, `MOZ_ENABLE_WAYLAND=1`, `ELECTRON_OZONE_PLATFORM_HINT=wayland`).
  - `scale`: optional float (`0.5..4.0`) setting `ROBOT_APP_SCALE` and `XCURSOR_SIZE` (Wayland apps receive per-window scaling directly from `robot-linux-compositor`).
  - `args`: optional string array appended after the `.desktop` `Exec` command.
  - `extraEnv`: optional string-to-string map applied after default environment variables (isolated compositor keys `WAYLAND_DISPLAY`, `WAYLAND_SOCKET`, `ROBOT_WM_WAYLAND_DISPLAY` cannot be overridden).
  - `Terminal=true` apps are automatically wrapped in an available terminal emulator (`foot`, `kitty`, `alacritty`, `konsole`, `xfce4-terminal`, `lxterminal`, `gnome-terminal`, `xterm`).
  - Response: `{"id":41,"ok":true,"pid":12345,"waylandDisplay":"wayland-linux","x11Display":":0","allowXwayland":true}`
- `{"id":44,"cmd":"apps_launch_cmd","command":"glxgears","args":["-info"],"allowXwayland":true,"scale":2.0,"terminal":false,"cwd":"/home/hcg","extraEnv":{}}`
  - Also accepts `"argv":["glxgears","-info"]` instead of `"command"` + `"args"`. Supports all launch options (`allowXwayland`, `scale`, `terminal`, `cwd`, `extraEnv`).
  - Response: `{"id":44,"ok":true,"pid":12346,"waylandDisplay":"wayland-linux","x11Display":":0","allowXwayland":true}`
- `{"id":45,"cmd":"linux_wm_status"}`
  - Checks `$XDG_RUNTIME_DIR/robot-linux-compositor.env`, `/run/robot-bridge/linux-wm.sock`, Wayland socket, and live `robot-linux-compositor` process.
  - Response: `{"id":45,"ok":true,"running":true,"waylandDisplay":"wayland-linux","x11Display":":0","socketPath":"/run/robot-bridge/linux-wm.sock"}`
- `{"id":42,"cmd":"open_uri","uri":"https://lineageos.org"}` (invokes host `xdg-open` inside `robot-linux-compositor`'s session)
  -> `{"id":42,"ok":true}`

### 4.5 Systemd Service Management (`LinuxServices`)
Authorized for `wheel` via `org.freedesktop.systemd1.*` in `/usr/share/polkit-1/rules.d/60-robot-shell-system.rules` (with `sudo -n systemctl` / `sudo -n journalctl` fallback for system scope).
- `{"id":50,"cmd":"svc_list","scope":"system"|"user","state":"all"|"active"|"failed"|"inactive"|"enabled"|"disabled","query":"","offset":0,"limit":300}`
  -> `{"id":50,"ok":true,"scope":"system","total":182,"allCount":182,"activeCount":45,"failedCount":0,"offset":0,"hasMore":false,"services":[{"name":"NetworkManager.service","description":"...","loadState":"loaded","activeState":"active","subState":"running","unitFileState":"enabled"},...]}`
- `{"id":51,"cmd":"svc_detail","scope":"system"|"user","unit":"NetworkManager.service","includeUnitFile":false}`
  -> `{"id":51,"ok":true,"unit":{"name":"...","scope":"system","description":"...","loadState":"loaded","activeState":"active","subState":"running","unitFileState":"enabled","fragmentPath":"...","serviceType":"dbus","mainPid":123,"memoryBytes":...,"tasksCurrent":...,"activeEnterMs":...,"canStart":true,"canStop":true,"canReload":true,"requires":[...],"wants":[...],"after":[...]}}`
- `{"id":52,"cmd":"svc_action","scope":"system"|"user","unit":"NetworkManager.service","action":"start"|"stop"|"restart"|"reload"|"enable"|"disable"|"mask"|"unmask"|"reset_failed"}`
  -> `{"id":52,"ok":true,"unit":{...}}`
- `{"id":53,"cmd":"svc_daemon_reload","scope":"system"|"user"}` -> `{"id":53,"ok":true}`
- `{"id":54,"cmd":"svc_logs","scope":"system"|"user","unit":"NetworkManager.service","lines":100}` -> `{"id":54,"ok":true,"unit":"...","scope":"system","logs":"..."}`

### 4.6 Pacman & AUR (`yay@archlinuxcn`) Package Management (`ArchPackages`)
Read-only queries scan `/var/lib/pacman/local` and call `pacman`/`yay`; mutating operations execute in a serialized background job worker streaming ANSI-stripped log lines on `sys.sock` topic `"pkg"` (`pkg_job_started`, `pkg_job_log`, `pkg_job_finished`). `yay` executes as the non-root session user (`makepkg` requirement) with `--sudo=/usr/bin/sudo --sudoflags=-n`.
- `{"id":60,"cmd":"pkg_status"}` -> `{"id":60,"ok":true,"pacmanAvailable":true,"pacmanVersion":"...","yayAvailable":true,"yayVersion":"...","archlinuxcnConfigured":true,"archlinuxcnKeyringInstalled":true,"dbLocked":false,"installedCount":...,"explicitCount":...,"foreignCount":...,"orphanCount":...,"repos":[...],"activeJob":{...}}`
- `{"id":61,"cmd":"pkg_list","filter":"all"|"explicit"|"aur"|"orphans","query":"","offset":0,"limit":150}` -> `{"id":61,"ok":true,"total":...,"offset":0,"hasMore":false,"packages":[...]}`
- `{"id":62,"cmd":"pkg_search","query":"htop","source":"all"|"repo"|"aur","limit":80}` -> `{"id":62,"ok":true,"total":...,"yayAvailable":true,"yayMissing":false,"packages":[...]}`
- `{"id":63,"cmd":"pkg_info","name":"htop","source":"auto"|"local"|"repo"|"aur","includeFiles":false}` -> `{"id":63,"ok":true,"package":{...}}`
- `{"id":64,"cmd":"pkg_updates","includeAur":true,"refreshDb":true}` (uses shadow non-root `--dbpath` when `refreshDb:true`) -> `{"id":64,"ok":true,"total":...,"yayAvailable":true,"updates":[...]}`
- Mutating job commands (return `{"ok":true,"jobId":N}` and stream `pkg_job_*` events):
  - `pkg_install` (`packages`, `source`: `"auto"|"repo"|"aur"`, `reinstall`)
  - `pkg_remove` (`packages`, `purge`: `true`, `cascade`: `false`)
  - `pkg_upgrade` (`includeAur`: `true`)
  - `pkg_sync`
  - `pkg_clean_cache` (`all`: `false`)
  - `pkg_remove_orphans`
  - `pkg_aur_setup` (`mirror` optional, defaults to `https://repo.archlinuxcn.org/$arch` via `/usr/bin/robot-archlinuxcn-setup`)
- Job & lock control:
  - `{"id":65,"cmd":"pkg_job_status","sinceSeq":0}` -> `{"id":65,"ok":true,"jobId":1,"running":true,"status":"running","lines":[...]}`
  - `{"id":66,"cmd":"pkg_job_cancel"}` -> `{"id":66,"ok":true,"cancelling":true}`
  - `{"id":67,"cmd":"pkg_clear_lock"}` (refuses if `pacman` or a job is active) -> `{"id":67,"ok":true,"removed":true}`

---

## 5. `/run/robot-bridge/hal.sock` — Mainline Hardware HAL Bridge

### 5.1 Subscriptions
- `{"id":1,"cmd":"subscribe","topics":["calls","sms","sensors","health","fold","network","gnss"],"sensorPeriodMs":50}`
  -> `{"id":1,"ok":true}` (immediately pushes `wifi_changed`, `wifi_ap_changed`, and `modem_changed` snapshots when `"network"` is subscribed)

### 5.2 Battery / Health (`/sys/class/power_supply/*` + UPower)
- `{"id":10,"cmd":"health_get"}`
  -> `{"id":10,"ok":true,"capacity":98,"status":"Charging","charging":true,"usbOnline":true,"wirelessOnline":false,"voltageUv":4458000,"currentUa":-44000,"powerUw":-196152,"tempDeciC":280,"health":"Good","timeToEmptySec":0,"timeToFullSec":0}`

### 5.3 Sensors (Qualcomm SSC ADSP over `AF_QIPCRTR` + Direct IIO Sysfs + `iio-sensor-proxy` + Hinge Angle)
Primary path connects directly over `AF_QIPCRTR` to Qualcomm Snapdragon Sensor Core (`Service=400`, `SNS_CLIENT_API` QMI + SEE Protobuf in `bridge_ssc.c`, hot-refreshing if `hexagonrpcd-adsp-sensorspd` loads sensor registry after bridge boot and opening dedicated sensor sockets only while Android has each sensor enabled — zero idle ADSP wakeups). Falls back seamlessly to `/sys/bus/iio/devices/iio:device*` (ignoring ADC-only nodes like `spmi-adc5-gen3`), `net.hadess.SensorProxy`, and always-available Hall `hinge_angle` (`0.0°` folded / `180.0°` unfolded) from `robot-wm`.
- `{"id":11,"cmd":"sensors_list"}`
  -> `{"id":11,"ok":true,"sensors":[{"type":"accelerometer","handle":1,"name":"...","vendor":"...","maxRange":78.4532,"resolution":0.0024},{"type":"gyroscope","handle":2,...},{"type":"light","handle":3,...},{"type":"proximity","handle":4,...},{"type":"hinge_angle","handle":5,"name":"...","vendor":"...","maxRange":180.0,"resolution":1.0},{"type":"magnetic_field","handle":6,...},{"type":"gravity","handle":7,"name":"...","vendor":"...","maxRange":19.6133,"resolution":0.0024}]}`
- `{"id":12,"cmd":"sensors_get"}`
  -> `{"id":12,"ok":true,"tsNs":...,"accel":[0.0,9.81,0.0],"hasAccel":true,"accelAccuracy":3,"gyro":[0.0,0.0,0.0],"hasGyro":false,"gyroAccuracy":3,"mag":[0.0,0.0,0.0],"hasMag":false,"magAccuracy":3,"gravity":[0.0,9.81,0.0],"hasGravity":true,"gravityAccuracy":3,"lightLux":120.0,"hasLight":true,"proximityNear":false,"hasProximity":false,"proximityDistanceCm":5.0,"hingeAngle":180.0,"folded":false,"orientation":"normal"}`
- `{"id":13,"cmd":"sensors_set_active","sensor":"accelerometer"|"gyroscope"|"magnetic_field"|"gravity"|"light"|"proximity"|"hinge_angle"|"all","enabled":true,"periodMs":20}`
  -> `{"id":13,"ok":true}`
- Push event (while subscribed & active):
  `{"event":"sensor_sample","tsNs":...,"accel":[...],"hasAccel":true,"accelAccuracy":3,"gyro":[...],"hasGyro":false,"gyroAccuracy":3,"mag":[...],"hasMag":false,"magAccuracy":3,"gravity":[...],"hasGravity":true,"gravityAccuracy":3,"lightLux":...,"hasLight":false,"proximityNear":false,"hasProximity":false,"proximityDistanceCm":5.0,"hingeAngle":180.0,"folded":false,"orientation":"normal"}`

### 5.4 Cellular Telephony & SMS (Dual-SIM DSDS: `modemmanager-fix` + direct `AF_QIPCRTR` QMI `DMS`/`UIM`/`NAS`/`VOICE`/`WMS` + `org.blanc.DualSimData` + `callaudiod`)
- `{"id":20,"cmd":"modem_state"}` (alias `modem_status`)
  -> `{"id":20,"ok":true,"available":true,"present":true,"state":"connected","simPresent":true,"simReady":true,"simState":"ready","simIccid":"...","simImsi":"...","simOperatorName":"CMLink","simOperatorCode":"45412","simMcc":"454","simMnc":"12","simGid1":"","simGid2":"","operator":"CHINA MOBILE","operatorCode":"46000","mcc":"460","mnc":"00","registrationState":"roaming","roaming":true,"accessTech":"LTE","accessTechCode":"lte","signalQuality":88,"signalDbm":-58,"signalLevel":4,"dataEnabled":true,"dataConnected":true,"apn":"cmhk","ipv4":"...","prefix":24,"gateway":"...","dns":"...","dns2":"...","mtu":1500,"interface":"qmapmux0.0","phoneNumber":"","imei":"...","imei2":"...","imeiSv":"...","preferredDataSlot":0,"slots":[{"slot":0,...,"cellId":...,"tac":...,"simEid":"...","simIsEuicc":true,"imei":"..."},{"slot":1,...,"cellId":...,"tac":...,"simEid":"","simIsEuicc":false,"imei":"..."}]}`
  - `imei`, `imei2`, and `imeiSv` are queried dynamically over `AF_QIPCRTR` `QMI_DMS` (`BIND_SUBSCRIPTION` `0x0054` `1=PRIMARY`/`2=SECONDARY` + `GET_IDS` `0x0025`, with ModemManager fallback for slot 1) and cached across transient modem states.
  - `slots[0]` represents Physical/Logical Slot 1 (backed by ModemManager + QMI UIM/NAS CellID/TAC/RSRP enrichment); `slots[1]` represents Physical/Logical Slot 2 (backed directly by `AF_QIPCRTR` QMI UIM Secondary GW + QMI NAS Sub 1 + `org.blanc.DualSimData` `qmapmux0.1` bearer state).
  - Top-level `dataConnected`, `apn`, `ipv4`, `prefix`, `gateway`, `dns`, `dns2`, `mtu`, `interface` mirror whichever slot matches `preferredDataSlot` (`0` or `1`).
- `{"id":200,"cmd":"modem_set_data_enabled","enabled":true}` (aliases `mobile_data_set_enabled`, `wwan_set_enabled`)
- `{"id":202,"cmd":"modem_set_data_slot","slot":0|1}` -> switches preferred mobile data SIM (`0` = Slot 1 `qmapmux0.0`, `1` = Slot 2 `qmapmux0.1`) via `org.blanc.DualSimData.SetPreferredDataSlot`, preventing roaming leakage on the non-preferred SIM.
- `{"id":201,"cmd":"network_snapshot"}` -> `{"id":201,"ok":true,"wifi":{...},"modem":{...},"airplane":false}`
- `{"id":21,"cmd":"call_list","slot":0|1}` (`slot` optional; omit for both slots) -> `{"id":21,"ok":true,"calls":[{"slot":0|1,"path":"...","number":"...","direction":"...","state":"...","stateReason":"...","multiparty":false},...]}`
- `{"id":22,"cmd":"call_dial","number":"+8610086","slot":0|1}` (`slot` optional, defaults to `0`) -> `{"id":22,"ok":true,"slot":0,"path":"/org/freedesktop/ModemManager1/Call/0"}` (or `"slot":1,"path":"qmi-voice://slot2/call/1"`)
- `{"id":23,"cmd":"call_answer","path":"..."}` / `call_hangup` / `{"cmd":"call_dtmf","path":"...","tones":"123"}` -> dispatches automatically to ModemManager (Slot 0) or QMI VOICE Sub 1 (Slot 1) based on `path`
- `{"id":24,"cmd":"call_audio_mode","mode":1}` (`0`=default, `1`=voice call)
- `{"id":25,"cmd":"call_audio_speaker","enabled":true}` / `{"cmd":"call_audio_mute","muted":false}`
- `{"id":26,"cmd":"sms_list","slot":0|1}` (`slot` optional; omit for both slots) -> `{"id":26,"ok":true,"messages":[{"slot":0|1,"path":"...","number":"...","text":"...","pduHex":"...","timestamp":"...","state":"...","pduType":"..."},...]}`
- `{"id":27,"cmd":"sms_send","slot":0|1,"number":"+86...","text":"Hello","pduHex":"..."}` (`slot` defaults to `0`; Slot 1 accepts raw 3GPP TPDU `pduHex` for direct `QMI_WMS` `RAW_SEND` or falls back to `number`+`text`) -> `{"id":27,"ok":true}`
- `{"id":28,"cmd":"sms_delete","path":"..."}` -> dispatches automatically to ModemManager (Slot 0) or QMI WMS Sub 1 (Slot 1)
- Push events:
  - `{"event":"call_state","call":{"slot":0|1,"path":"...","number":"...","direction":"incoming","state":"ringing_in",...}}`
  - `{"event":"sms_received","sms":{"slot":0|1,"path":"...","number":"...","text":"...","pduHex":"...","timestamp":"...","state":"received","pduType":"deliver"}}`
  - `{"event":"modem_changed", ...modem_state fields...}` (topic `"network"`)

### 5.5 NetworkManager (Wi-Fi / Hotspot SoftAP / Mobile Data / Airplane Mode)
- `{"id":30,"cmd":"wifi_state"}` (alias `wifi_status`) -> `{"id":30,"ok":true,"enabled":true,"connected":true,"ssid":"...","bssid":"...","frequencyMhz":6135,"signal":100,"rssiDbm":-50,"bitrateKbps":2305600,"linkSpeedMbps":2305,"security":"WPA3","ip":"...","ipv4":"...","prefix":24,"gateway":"...","dns":"...","interface":"wlp1s0","factoryMac":"98:2b:a6:da:a0:dc","macAddress":"9a:41:...","macRandomization":"randomized","clonedMacAddress":"9a:41:..."}`
- `{"id":31,"cmd":"wifi_set_enabled","enabled":true}` / `wifi_scan` (triggers scan + returns `"aps"` & `"savedNetworks"`) / `wifi_disconnect` (waits briefly for NM `State <= 30` so immediate reconnect cleanly applies MAC changes)
- `{"id":32,"cmd":"wifi_list"}` -> `{"id":32,"ok":true,"aps":[{"ssid":"...","bssid":"...","strength":100,"rssiDbm":-50,"security":"WPA3","frequencyMhz":6135,"connected":true,"saved":true,"macRandomization":"randomized","clonedMacAddress":"..."},...],"savedNetworks":[{"ssid":"...","security":"WPA3","macRandomization":"randomized","clonedMacAddress":"..."},...]}`
- `{"id":33,"cmd":"wifi_connect","ssid":"...","password":"...","security":"WPA3","macRandomization":"randomized"|"device"|"non_persistent","randomizedMac":"xx:xx:xx:xx:xx:xx"}` / `{"cmd":"wifi_forget","ssid":"..."}`
- `{"id":39,"cmd":"wifi_set_mac_randomization","ssid":"...","macRandomization":"randomized"|"device"|"non_persistent","randomizedMac":"xx:xx:xx:xx:xx:xx"}`
  -> Updates the saved NetworkManager profile's `802-11-wireless.cloned-mac-address` (`"permanent"`, `"random"`, `"stable"`, or explicit locally-administered unicast MAC) via `nmcli connection modify uuid <uuid>` without disturbing stored PSKs.
- `{"id":34,"cmd":"mobile_data_status"}` / `{"cmd":"mobile_data_set_enabled","enabled":true}`
- `{"id":35,"cmd":"airplane_get"}` / `{"cmd":"airplane_set","enabled":false}`
- **Wi-Fi Hotspot / SoftAP** (`ipv4.method=shared`, `ipv6.method=disabled` on `wlp1s0` via NetworkManager D-Bus with safe `nmcli` fallback; password buffers cleared with `explicit_bzero()`):
  - `{"id":36,"cmd":"wifi_ap_state"}` (alias `wifi_ap_status`)
    -> `{"id":36,"ok":true,"active":true,"state":"active","ssid":"Razr Fold","security":"WPA2","band":"2.4GHz","frequencyMhz":2437,"channel":6,"hidden":false,"interface":"wlp1s0","ipv4":"10.42.0.1","prefix":24,"clientCount":1}`
    (`state`: `"inactive"` | `"starting"` | `"active"` | `"stopping"`)
  - `{"id":37,"cmd":"wifi_ap_start","ssid":"Razr Fold","password":"changeme123","security":"WPA2","band":"2.4GHz","hidden":false,"channel":0}`
    - `ssid` optional (default `"Razr Fold"`, 1..32 bytes); `password` 8..63 chars unless `security` is `"Open"`; `security`: `"WPA2"` | `"WPA3"` | `"WPA2/WPA3"` | `"Open"` (defaults to `"WPA2"` if password supplied, else `"Open"`); `band`: `"2.4GHz"` | `"5GHz"` (default `"2.4GHz"`); `hidden` optional bool (default `false`); `channel` optional int (`0` = auto).
    - Response: `{"id":37,"ok":true, ...same fields as wifi_ap_state...}`
  - `{"id":38,"cmd":"wifi_ap_stop"}`
    -> `{"id":38,"ok":true,"active":false,"state":"inactive"}`
- Push events (topic `"network"`):
  - `{"event":"wifi_changed", ...wifi_state fields...}`
  - `{"event":"wifi_ap_changed", ...wifi_ap_state fields...}`

### 5.6 BlueZ (Bluetooth Control Fallback)
- `{"id":40,"cmd":"bt_status"}` -> `{"id":40,"ok":true,"powered":true}`
- `{"id":41,"cmd":"bt_set_powered","powered":true}` / `bt_discovery_start` / `bt_discovery_stop`
- `{"id":42,"cmd":"bt_list_devices"}` -> `{"id":42,"ok":true,"devices":[...]}`
- `{"id":43,"cmd":"bt_pair","address":"AA:BB:..."}` / `bt_connect` / `bt_disconnect` / `bt_remove`

### 5.7 PipeWire Audio Volume/Route & Haptics (`EV_FF` + Sysfs)
- `{"id":50,"cmd":"audio_get_volume","stream":0}` (`0`=master,`1`=media,`2`=call,`3`=alarm,`4`=ring,`5`=mic)
  -> `{"id":50,"ok":true,"volume":40,"muted":false}`
- `{"id":51,"cmd":"audio_set_volume","stream":0,"volume":60}` / `{"cmd":"audio_set_muted","stream":0,"muted":false}`
- `{"id":52,"cmd":"audio_list_nodes"}` / `{"cmd":"audio_set_default_node","nodeId":43}`
- `{"id":53,"cmd":"haptics_vibrate","durationMs":25,"amplitude":0.7}`
  - Scans `/dev/input/event*` for mainline `EV_FF` + `FF_RUMBLE` capability (`EVIOCGBIT(EV_FF)`, preferring internal `"haptics"`/`"vibrator"` devices such as `qcom-spmi-haptics` and ignoring external USB/BT gamepads) and plays a timed `FF_RUMBLE` effect scaled by `amplitude` (`0.0..1.0`, default `0.7`), falling back to `/sys/class/leds/vibrator` and `/sys/class/timed_output/vibrator`.
  - `durationMs`: `0` cancels active vibration; `1..5000` plays timed vibration.
  - Response: `{"id":53,"ok":true}` (or `{"id":53,"ok":false,"error":"vibrator unavailable"}`).
- `{"id":54,"cmd":"haptics_stop"}`
  -> `{"id":54,"ok":true}` (cancels any active `EV_FF` or sysfs vibration).

### 5.8 GNSS / GPS (`org.freedesktop.ModemManager1.Modem.Location` + direct `AF_QIPCRTR` `QMI_LOC` fallback)
Primary path enables `MM_MODEM_LOCATION_SOURCE_GPS_RAW` (`0x2`) and `MM_MODEM_LOCATION_SOURCE_GPS_NMEA` (`0x4`) over system D-Bus while preserving non-GPS sources (such as `3GPP_LAC_CI`), parsing raw coordinates + NMEA 0183 (`RMC`/`GGA`/`GSA`). On modems where ModemManager's `QMI_LOC_REG_EVENTS (0x0021)` is rejected (e.g., Qualcomm SM8845 `MPSS.DE.9.0` returning QMI error `48 InvalidArgument`), `robot-linux-bridge` transparently falls back to direct non-root `AF_QIPCRTR` `QMI_LOC` (Service `16`, `INFORM_CLIENT_REV 0x0020` -> `LOC_START 0x0022` -> periodic `GET_BEST_AVAILABLE_POSITION 0x0067` polling -> `LOC_STOP 0x0023`), filtering indoor unfixed `(0,0)` / `horUncCircular >= 100000m` indications so `hasFix` stays `false` until a genuine fix is acquired. Automatically releases GPS sources / sends `QMI_LOC_STOP` on `gnss_stop` or when the last `gnss_start` client disconnects.
- `{"id":60,"cmd":"gnss_start","intervalMs":1000}` (`intervalMs` optional, default `1000`, clamped `0..60000`; optional `"raw":true,"nmea":true` default `true`; automatically subscribes the calling client to topic `"gnss"`)
  -> `{"id":60,"ok":true,"active":true,"available":true,"capabilities":7,"enabledSources":6,"intervalMs":1000}`
- `{"id":61,"cmd":"gnss_stop"}`
  -> `{"id":61,"ok":true,"active":false}`
- `{"id":62,"cmd":"gnss_get"}`
  -> `{"id":62,"ok":true,"available":true,"active":true,"hasFix":true,"latitude":38.889722,"longitude":-77.008889,"hasAltitude":true,"altitude":33.5,"hasSpeed":true,"speedMps":0.52,"hasBearing":true,"bearingDeg":182.4,"hasAccuracy":true,"accuracyM":5.0,"hasVerticalAccuracy":false,"verticalAccuracyM":0.0,"satellites":8,"hdop":1.0,"utc":"2026-12-30T11:30:15Z","timestampMs":1798630215000,"elapsedRealtimeNs":123456789000,"nmea":"$GPRMC,...\r\n$GPGGA,..."}`
- Push event (topic `"gnss"`):
  `{"event":"gnss_location", ...same fields as gnss_get...}`

---

## 6. `/run/robot-bridge/camera.sock` — Zero-EBUSY PipeWire Camera Bridge (`SCM_RIGHTS` `memfd`)

Enumerates PipeWire `Video/Source` nodes (`libcamera_input.*`) via `pw-dump` (UTF-8 clean, back cameras ordered first, **never loads `libcamera.so` in-process** so `/dev/media0[qcom-camss]` stays owned exclusively by `wireplumber` with zero `-16 EBUSY`!).

- `{"id":1,"cmd":"camera_list"}`
  -> `{"id":1,"ok":true,"cameras":[{"index":0,"id":"libcamera_input._base_soc_0_cci_941b000_i2c-bus_1_camera_10","facing":"back","rotation":90,"name":"内置后摄像头","sensor":"sony-lyt"}, ...]}`
- `{"id":2,"cmd":"camera_start","cameraId":"libcamera_input....","width":1280,"height":720,"fps":30,"format":"RGBA"}`
  (`format`: `"RGBA"`, `"NV12"`, or `"YUY2"`, default `"RGBA"`; `cameraId` accepts PipeWire `node.name`, `/base/...` path, index `"0"`, or omitted for primary back camera.)
  - Reply is sent via `sendmsg()` carrying **1 `SCM_RIGHTS` `memfd` fd** (`size = slots * slot_size`, `slots = 2`):
    `{"id":2,"ok":true,"streamId":1,"width":1280,"height":720,"stride":5120,"format":"RGBA","slotSize":3686400,"slots":2}`
  - Note: If the requested resolution cannot negotiate on a sensor, `robot-linux-bridge` transparently falls back to native PipeWire sensor dimensions (e.g., `640x480`) and reports the actual negotiated `width`/`height`/`stride` in the reply!
  - On every frame, host writes pixels into `memfd` offset `slot * slotSize` and emits:
    `{"event":"camera_frame","streamId":1,"slot":0,"seq":1,"width":1280,"height":720,"stride":5120,"size":3686400,"tsNs":...}`
- `{"id":3,"cmd":"camera_capture_jpeg","streamId":1,"outputPath":"/run/robot-bridge/snap.jpg","quality":90}`
  -> `{"id":3,"ok":true,"path":"/run/robot-bridge/snap.jpg"}`
- `{"id":4,"cmd":"camera_stop","streamId":1}`
  -> `{"id":4,"ok":true}` (also automatically stops & releases the PipeWire stream if the client disconnects!)
- `{"id":5,"cmd":"flashlight_set","enabled":true,"intensity":0.8}`
  -> `{"id":5,"ok":true}`

---

## 7. `/run/robot-bridge/bt-hci.sock` — Host Bluetooth HCI User-Channel Proxy (`robot-bt-hci`)

Linux 7.4 restricts `socket(AF_BLUETOOTH, ...)` to `init_net`, so Waydroid LXC's network namespace cannot open `HCI_CHANNEL_USER` directly. `robot-bt-hci` runs as a tiny systemd system service (`/usr/lib/systemd/system/robot-bt-hci.service`, `CAP_NET_ADMIN`, `Before=waydroid-container.service`) in host `init_net`:

- **Socket**: `/run/robot-bridge/bt-hci.sock` (`AF_UNIX`, `SOCK_SEQPACKET`, mode `0666`, `SO_PEERCRED` allows UID `0`, `1000`, `1002`).
- **Session Lifecycle**: At startup (before `READY=1` / Waydroid launch) and on every client connect, runtime-masks `bluetooth.service` (`MaskUnitFiles(..., runtime=true, force=true)` + `Reload()`, preventing WirePlumber D-Bus activation of `dbus-org.bluez.service` from racing `hci0`) and synchronously waits for `StopUnit("bluetooth.service")` to settle, unblocks Bluetooth rfkill, runs `HCIDEVDOWN` on `hci0`, binds kernel `HCI_CHANNEL_USER` (exclusive raw access to `blanc`'s Qualcomm BT 6.0 controller), drains stale kernel rx packets, and drops any unsolicited HCI event (`0x04`) arriving before Android sends its first `HCI_COMMAND` (`0x01`). On client disconnect, closes `hci0` immediately so Bluetooth OFF→ON toggles reconnect cleanly; on clean service stop (`SIGTERM`/`SIGINT`), unmasks `bluetooth.service`.
- **Framing**: Each `SOCK_SEQPACKET` datagram carries ONE exact H4 HCI packet `[type_byte][payload...]` (`0x01` Command, `0x02` ACL, `0x03` SCO, `0x04` Event, `0x05` ISO; max 4096 bytes).

---

## 7b. Waydroid LXC Drop-In (`/etc/robot-shell/waydroid-bridge.lxc`)

Installed alongside `robot-linux-bridge` and included from `/var/lib/waydroid/lxc/waydroid/config`:
- Writable `tmpfs` on `/metadata` (Android 16 `aconfigd`), bind-mounts for `/run/robot-bridge` and `/home/hcg -> /run/linux-home`.
- **Qualcomm Iris VPU40 hardware video codec & DMA-BUF heap**: safe `optional` bind-mounts for stable udev symlinks `/dev/video-dec0` (`qcom-iris-decoder`) and `/dev/video-enc0` (`qcom-iris-encoder`), fallback nodes `/dev/video15` & `/dev/video16`, and `/dev/dma_heap/system` (all mode `0666` via `/usr/lib/udev/rules.d/99-zz-robot-shell-hardware.rules`, sorting after `/etc/udev/rules.d/99-blanc-hw.rules` and never touching CAMSS `/dev/video0..14`). Note: `/sys/class/thermal` is already exposed read-only via Waydroid's `/sys` mount.
- **STMicroelectronics ST21NFC (`/dev/st21nfc`)**: safe `optional` bind-mount for `/dev/st21nfc` (`SUBSYSTEM=="misc", KERNEL=="st21nfc"`, mode `0666` in `99-zz-robot-shell-hardware.rules`) so Android's native `android.hardware.nfc-service.st` (UID `1027` `nfc`) + `NfcNci` accesses the ST21NFC I2C controller directly.
- **Dedicated dual-SIM cellular veths (`rmnet0` for Slot 1, `rmnet1` for Slot 2)**:
  - `lxc.net.1`: `name = rmnet0`, `hwaddr = 00:16:3e:f9:d3:04`, `link = waydroid0`, `mtu = 1500` (static container IPv4 `192.168.240.200/24`).
  - `lxc.net.2`: `name = rmnet1`, `hwaddr = 00:16:3e:f9:d3:05`, `link = waydroid0`, `mtu = 1500` (static container IPv4 `192.168.240.201/24`).
  - Both share `waydroid0` (`192.168.240.0/24`, gateway & DNS `192.168.240.1`, host NAT masquerade to `wlp1s0`/`qmapmux0.0`/`qmapmux0.1`).
  - `EthernetNetworkFactory` manages only `eth0` and ignores `rmnet*`, giving Android `Telephony` exclusive L3 ownership of `rmnet0` and `rmnet1`.

---

## 7c. `/run/robot-bridge/usb.sock` — Shared USB Composite Gadget & OTG Storage (`robot-usb-mgr`)

`robot-usb-mgr` runs as a root systemd service (`/usr/lib/systemd/system/robot-usb-mgr.service`, `Before=waydroid-container.service`) in host `init_net` and host mount namespace so **both Arch Linux and LineageOS 23.2 share the single Type-C port without fighting over the UDC or USB drives**:

- **Socket**: `/run/robot-bridge/usb.sock` (`AF_UNIX`, `SOCK_STREAM`, mode `0666`, `SO_PEERCRED` allows UID `0`, `1000`, host `getuid()`).
- **Shared USB Composite Gadget (ConfigFS + FunctionFS)**:
  - Owns `/sys/kernel/config/usb_gadget/blanc` and mounts FunctionFS instances at `/dev/usb-ffs/{adb,mtp,ptp}` (`MS_SHARED` on host, `rbind,rslave` into Waydroid LXC).
  - Always preserves Linux `rndis.usb0` (`172.16.42.1/24` SSH/management) across every Android USB mode switch, composing `rndis.usb0` + optional `acm.usb0` + ready `ffs.adb` + ready `ffs.mtp`/`ffs.ptp`.
  - Verifies `/dev/usb-ffs/<fn>/ep1` readiness before UDC rebind (with automatic deferred reconciliation and atomic rollback to `RNDIS+ACM` on any kernel bind error).
  - Enables/disables host `usb0` IPv4 NAT masquerade (`nft` table `inet robot_usb_tether`) and `systemd-networkd` DHCP `EmitRouter=yes`/`EmitDNS=yes` drop-in when Android enables USB tethering (`FUNCTION_RNDIS`/`FUNCTION_NCM`).
  - Consumed by `android.hardware.usb-service.blanc` (`IUsb` V3 + `IUsbGadget` V1).
- **Shared USB OTG Storage (Simultaneous Linux + Android Read/Write)**:
  - Sets up `/run/robot-usb-storage` as `MS_SHARED` (bind-mounted `rbind,rslave` into Waydroid LXC).
  - Watches `NETLINK_KOBJECT_UEVENT` for USB block partitions (`vfat`, `exfat`, `ntfs3`/`ntfs-3g`, `ext4`, `f2fs`, `btrfs`), mounts with dual-OS RW permissions (`uid=1000,gid=1023,dmask=0000,fmask=0000`), creates Linux convenience symlinks under `/run/media/hcg/<label>`, and pushes `usb_storage_added`/`usb_storage_removed` events so `RobotBridgeSyncService` registers native Android `vold` `StubVolume`s (visible simultaneously in Linux `/run/media/hcg/` + `/run/robot-usb-storage/` and Android Files/DocumentsUI/MediaStore/Settings).
- **Commands**:
  - `{"id":1,"cmd":"ping"}`
  - `{"id":2,"cmd":"subscribe","topics":["gadget","port","storage"]}`
  - `{"id":3,"cmd":"usb_gadget_get"}` -> `{"id":3,"ok":true,"functions":5,"applied":true,"tetheringEnabled":false,"udc":"a600000.usb","udcState":"configured","speed":"high-speed","activeFunctions":["rndis","mtp","adb"],"ffsReady":{"adb":true,"mtp":true,"ptp":true}}`
  - `{"id":4,"cmd":"usb_gadget_set","functions":5,"timeoutMs":2000}` -> rebinds composite gadget preserving `rndis.usb0`
  - `{"id":5,"cmd":"usb_gadget_reset"}`
  - `{"id":6,"cmd":"usb_port_get"}` -> `{"id":6,"ok":true,"portName":"port0","connected":true,"dataRole":"device","powerRole":"sink","mode":"ufp","canChangeMode":true,"canChangeDataRole":true,"canChangePowerRole":true,"udc":"a600000.usb","udcState":"configured","speed":"high-speed"}`
  - `{"id":7,"cmd":"usb_port_switch_role","portName":"port0","roleType":"data"|"power"|"mode","role":"host"|"device"|"source"|"sink"|"dual"}`
  - `{"id":8,"cmd":"usb_storage_list"}` -> `{"id":8,"ok":true,"storageRoot":"/run/robot-usb-storage","volumes":[{"devName":"sda1","devPath":"/dev/sda1","fsUuid":"1234-ABCD","fsType":"vfat","label":"USB Drive","mountPath":"/run/robot-usb-storage/1234-ABCD","linuxAlias":"/run/media/hcg/USB Drive","readOnly":false,"sizeBytes":...}]}`
  - `{"id":9,"cmd":"usb_storage_rescan"}`
  - `{"id":10,"cmd":"usb_storage_eject","fsUuid":"1234-ABCD"}` (flushes `sync()`, unmounts both Linux & Android views cleanly)
- **Push Events**:
  - `{"event":"usb_gadget_changed", ...}`
  - `{"event":"usb_port_changed", ...}`
  - `{"event":"usb_storage_added","volume":{...}}`
  - `{"event":"usb_storage_removed","ejected":true|false,"volume":{...}}`

---

## 8. `/run/robot-bridge/ime.sock` — Fcitx5 / LibIME Chinese Pinyin Engine (`robot-fcitx-ime`)

`robot-fcitx-ime` runs as a lightweight C++20 user session daemon (`/usr/lib/systemd/user/robot-fcitx-ime.service`) linking upstream `libime` (`libIMEPinyin` + `libIMECore`) and `fcitx5` (`libFcitx5Utils`). It loads `/usr/share/libime/sc.dict`, `/usr/share/libime/extb.dict`, `/usr/lib/libime/zh_CN.lm` (+ `.predict`), all `/usr/share/fcitx5/pinyin/dictionaries/*.dict` (including `fcitx5-pinyin-zhwiki`), user custom dicts in `~/.local/share/fcitx5/pinyin/dictionaries/`, and persists user learning to `~/.local/share/fcitx5/pinyin/{user.dict,user.history}`.

Each connection holds an isolated `libime::PinyinContext` using the same NDJSON framing:
- `{"id":1,"cmd":"ping"}` -> `{"id":1,"ok":true,"engine":"fcitx5-libime","ready":true,"dictCount":N,"dicts":[...]}`
- `{"id":2,"cmd":"type","text":"nihao","limit":60}` / `{"cmd":"set","text":"nihao"}` / `{"cmd":"backspace"}` / `{"cmd":"candidates","offset":0,"limit":60}`
  -> `{"id":2,"ok":true,"done":false,"raw":"nihao","preedit":"ni hao","cursor":6,"selected":"","sentence":"你好","total":42,"candidates":["你好",...]}`
- `{"id":3,"cmd":"select","index":0,"predictLimit":20}`
  -> Full completion: `{"id":3,"ok":true,"done":true,"committed":"你好","predictions":["吗","的","啊",...]}` (automatically calls `learn()` + debounced atomic save)
  -> Partial completion: `{"id":3,"ok":true,"done":false,"preedit":"我想qu bei jing","selected":"我想","candidates":["去北京",...]}`
- `{"id":4,"cmd":"predict","context":["你好"],"limit":20}` -> `{"id":4,"ok":true,"predictions":[...]}`
- `{"id":5,"cmd":"punct","key":",","afterDigit":false}` -> `{"id":5,"ok":true,"text":"，"}` (official `punc.mb.zh_CN` with stateful paired quotes)
- `{"id":6,"cmd":"config","fuzzy":false,"correction":true,"shuangpin":"none"|"xiaohe"|"ziranma"|"ms"|"ziguang"|"abc"|"pinyin_jiajia"}` -> `{"id":6,"ok":true}`
- `{"id":7,"cmd":"reset","clearContext":false}` / `{"cmd":"reload"}` / `{"cmd":"learn","pinyin":"ni'hao","word":"你好"}`

---

## 9. Minimal LineageOS 23.2 Integration Map (for `@los-source-builder`)

1. **`hardware/waydroid/lights/Light.cpp`**: Connect to `/run/robot-bridge/sys.sock`, send `display_brightness_set` on `Type::BACKLIGHT`.
2. **`hardware/waydroid/sensors/Sensors.cpp`**: Connect to `/run/robot-bridge/hal.sock`, call `sensors_list`, `sensors_set_active`, and `subscribe` (`["sensors","fold"]`) to feed real IIO + `TYPE_HINGE_ANGLE` events into `poll()`.
3. **`hardware/waydroid/gatekeeper/` + Biometrics Fingerprint AIDL HAL**: Connect to `/run/robot-bridge/auth.sock` for real `hcg` Linux PAM verification (`pam_authenticate` / `pam_change_password`) and Goodix `fprintd` verify/enroll (`fp_verify_start`, `fp_enroll_start`).
4. **Health HAL / Battery**: Poll `health_get` (or subscribe `"health"`) on `/run/robot-bridge/hal.sock` (or read bind-mounted `/sys/class/power_supply`).
5. **Camera Provider HAL**: Connect to `/run/robot-bridge/camera.sock`, enumerate `camera_list`, stream zero-copy `memfd` frames (`camera_start` + `SCM_RIGHTS` + `camera_frame` events), and toggle dual-LED torch via `flashlight_set`.
6. **SystemServer / Settings Sync & RIL**: Small system service (`RobotBridgeSyncService`) connecting to `sys.sock` & `hal.sock` via `android.net.LocalSocket` to sync Locale/Timezone/NTP/Hostname/DarkTheme/FoldConfig/DPMS/Power actions and bridge `modemmanager-fix` + `callaudiod` + NetworkManager!
