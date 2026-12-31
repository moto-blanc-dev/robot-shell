# robot_shell

Original source-built **LineageOS 23.2 (Android 16 QPR2 / Material 3 Expressive)** WM (`SurfaceFlinger` + `WindowManagerService` + `WMShell`), Shell (`SystemUI`), `Launcher3`, `Settings`, and all original system apps running on mainline Arch Linux `aarch64` Wayland for Motorola Razr Fold (`blanc`, SM8845 / Adreno 829, Linux 7.4).

## Architecture (v1.0.0)

- **`native/robot-wm/`**: Slim `wlroots 0.20` 120Hz foldable Wayland hardware host owning physical `DSI-2` (`2232×2484@120Hz` inner) and `DSI-1` (`1080×2520@120Hz` outer), Goodix per-panel touch isolation, `display_control="android"` per-display DRM power & frame-synced backlight reveal, `systemd-logind` hardware key inhibition, and native Linux Wayland app stacking. See [native/robot-wm/PROTOCOL.md](native/robot-wm/PROTOCOL.md) and [docs/DUAL_DISPLAY_DESIGN.md](docs/DUAL_DISPLAY_DESIGN.md).
- **`bridge/`**: Native C11 mainline Linux hardware & system bridge (`robot-linux-bridge` + `robot-bt-hci` + `robot-usb-mgr`) providing PAM + Goodix `fprintd` lockscreen auth (`/run/robot-bridge/auth.sock`), bidirectional real Linux system settings sync (`locale1`, `timedate1`, `hostname1`, GTK dark theme, `/etc/blanc-fold.conf`), display power/brightness relay (`sys.sock`), NetworkManager / `modemmanager-fix` / `callaudiod` / PipeWire / battery / Hall hinge (`hal.sock`), zero-`EBUSY` PipeWire camera (`camera.sock`), exclusive `HCI_CHANNEL_USER` Bluetooth 6.0 `hci0` proxy (`bt-hci.sock`), and shared USB ConfigFS composite gadget (`RNDIS` + `ACM`/`ADB`/`MTP`/`PTP` + host NAT tethering) & shared USB OTG storage automounter (`usb.sock`). See [bridge/PROTOCOL.md](bridge/PROTOCOL.md).
- **`patches/lineage-23.2/`**: Minimal reproducible `git format-patch` series applied to LineageOS 23.2 + Waydroid `dev/lineage-23.2` (built incrementally in `/mnt/lineage-23.2`): native HWC 2.4 dual-`INTERNAL`-display HAL (`hwcomposer.blanc`), Adreno 829 `msm` DRM / Turnip / Freedreno Mesa, PAM + PIN/full-keyboard lockscreen, `BlancWifiBridge` + `BlancNetworkBridge`, AIDL V4 `android.hardware.radio-service.blanc` (`rmnet0`), AIDL V1 `android.hardware.bluetooth-service.blanc`, unified AIDL V3 `IUsb` + V1 `IUsbGadget` (`android.hardware.usb-service.blanc`), shared host USB OTG `StubVolume` bridge, `fprintd` biometrics, and removal of `Updater`/`WaydroidUpdater`.
- **`packaging/` + `scripts/build_packages.sh`**: Split `aarch64` Arch Linux `pacman` packaging (`robot-shell-wm`, `robot-shell-bridge`, `robot-shell-lineage`, `robot-shell-dm`, `robot-shell`).

## Build & Package

```bash
# Apply minimal LineageOS 23.2 patches onto /mnt/lineage-23.2
./patches/lineage-23.2/apply-blanc-patches.sh /mnt/lineage-23.2

# Build all 5 split aarch64 pacman packages into out/
./scripts/build_packages.sh
```
