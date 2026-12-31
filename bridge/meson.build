project('robot-linux-bridge', 'c', 'cpp',
  version: '1.0.0',
  default_options: [
    'c_std=gnu11',
    'cpp_std=gnu++20',
    'warning_level=2',
    'b_ndebug=if-release',
  ],
)

cc = meson.get_compiler('c')
cpp = meson.get_compiler('cpp')
add_project_arguments('-D_GNU_SOURCE', language: 'c')

libsystemd_dep = dependency('libsystemd')
gst_dep        = dependency('gstreamer-1.0')
gst_video_dep  = dependency('gstreamer-video-1.0')
gst_app_dep    = dependency('gstreamer-app-1.0')
glib_dep       = dependency('glib-2.0')
gobject_dep    = dependency('gobject-2.0')
threads_dep    = dependency('threads')
math_dep       = cc.find_library('m', required: false)
pam_dep        = cc.find_library('pam')

fcitx5_utils_dep = dependency('Fcitx5Utils')
libime_core_dep  = cpp.find_library('IMECore')
libime_py_dep    = cpp.find_library('IMEPinyin')
libime_inc       = include_directories(meson.get_external_property('sys_root', '') + '/usr/include/LibIME', is_system: true)

bridge_srcs = files(
  'src/bridge_json.c',
  'src/bridge_dbus.c',
  'src/bridge_auth.c',
  'src/bridge_polkit.c',
  'src/bridge_sys.c',
  'src/bridge_systemd.c',
  'src/bridge_pkg.c',
  'src/bridge_ssc.c',
  'src/bridge_dsds.c',
  'src/bridge_hal.c',
  'src/bridge_camera.c',
  'src/bridge_server.c',
  'src/main.c',
)

bridge_deps = [
  libsystemd_dep,
  gst_dep,
  gst_video_dep,
  gst_app_dep,
  glib_dep,
  gobject_dep,
  threads_dep,
  math_dep,
  pam_dep,
]

executable('robot-linux-bridge',
  bridge_srcs,
  include_directories: include_directories('src'),
  dependencies: bridge_deps,
  install: true,
)

executable('robot-bt-hci',
  files('src/bt_hci_proxy.c'),
  dependencies: [libsystemd_dep],
  install: true,
)

executable('robot-usb-mgr',
  files('src/usb_mgr.c', 'src/bridge_json.c'),
  include_directories: include_directories('src'),
  dependencies: [libsystemd_dep, threads_dep],
  install: true,
)

executable('robot-fcitx-ime',
  files('src/fcitx_ime_daemon.cpp'),
  include_directories: [libime_inc],
  dependencies: [
    libime_py_dep,
    libime_core_dep,
    fcitx5_utils_dep,
    libsystemd_dep,
    threads_dep,
  ],
  install: true,
)

# Systemd units, tmpfiles.d, LXC bind-mount drop-in, PAM, Polkit, and udev rules
install_data('data/robot-linux-bridge.service',
  install_dir: get_option('libdir') / 'systemd/user',
)

install_data('data/robot-fcitx-ime.service',
  install_dir: get_option('libdir') / 'systemd/user',
)

install_data('data/robot-bt-hci.service',
  install_dir: get_option('libdir') / 'systemd/system',
)

install_data('data/robot-usb-mgr.service',
  install_dir: get_option('libdir') / 'systemd/system',
)

install_data('data/robot-bridge.tmpfiles',
  install_dir: get_option('libdir') / 'tmpfiles.d',
  rename: 'robot-bridge.conf',
)

install_data('data/waydroid-bridge.lxc',
  install_dir: get_option('sysconfdir') / 'robot-shell',
)

install_data('data/robot-shell-password.pam',
  install_dir: get_option('sysconfdir') / 'pam.d',
  rename: 'robot-shell-password',
)

install_data('data/60-robot-shell-system.rules',
  install_dir: get_option('datadir') / 'polkit-1/rules.d',
)

install_data('data/98-robot-shell-hardware.rules',
  install_dir: get_option('libdir') / 'udev/rules.d',
  rename: '99-zz-robot-shell-hardware.rules',
)
