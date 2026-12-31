project(
  'robot-wm',
  'c',
  version: '1.0.0',
  license: 'MIT',
  default_options: [
    'c_std=c11',
    'warning_level=2',
    'werror=false',
  ],
)

cc = meson.get_compiler('c')

add_project_arguments(
  '-D_POSIX_C_SOURCE=200809L',
  '-D_GNU_SOURCE',
  '-DWLR_USE_UNSTABLE',
  '-Wno-unused-parameter',
  language: 'c',
)

wlroots = dependency('wlroots-0.20', version: '>=0.20.0')
wayland_server = dependency('wayland-server')
wayland_protos = dependency('wayland-protocols')
libinput = dependency('libinput')
libudev = dependency('libudev')
xkbcommon = dependency('xkbcommon')
libdrm = dependency('libdrm')
pixman = dependency('pixman-1')
json_c = dependency('json-c')
libsystemd = dependency('libsystemd', required: false)
math_dep = cc.find_library('m', required: false)

wayland_scanner = find_program('wayland-scanner')
wl_protocol_dir = wayland_protos.get_variable('pkgdatadir')

gen_server_header = generator(
  wayland_scanner,
  output: '@BASENAME@-protocol.h',
  arguments: ['server-header', '@INPUT@', '@OUTPUT@'],
)

proto_headers = [
  gen_server_header.process(
    files('protocols/wlr-layer-shell-unstable-v1.xml'),
  ),
  gen_server_header.process(
    files('protocols/wlr-output-power-management-unstable-v1.xml'),
  ),
  gen_server_header.process(
    wl_protocol_dir / 'stable/xdg-shell/xdg-shell.xml',
  ),
  gen_server_header.process(
    wl_protocol_dir / 'unstable/pointer-constraints/pointer-constraints-unstable-v1.xml',
  ),
]

sources = files(
  'src/main.c',
  'src/output.c',
  'src/fold.c',
  'src/splash.c',
  'src/xdg.c',
  'src/layer.c',
  'src/input.c',
  'src/ipc.c',
  'src/logind.c',
  'src/xwayland.c',
)

xwayland_opt = get_option('xwayland')
have_wlr_xwayland = wlroots.get_variable('have_xwayland', default_value: 'false') == 'true'
if xwayland_opt.enabled() and not have_wlr_xwayland
  error('xwayland option enabled, but wlroots-0.20 was built without XWayland')
endif
if not xwayland_opt.disabled() and have_wlr_xwayland
  add_project_arguments('-DHAVE_XWAYLAND=1', language: 'c')
endif

deps = [
  wlroots,
  wayland_server,
  libinput,
  libudev,
  xkbcommon,
  libdrm,
  pixman,
  json_c,
  math_dep,
]

if libsystemd.found()
  add_project_arguments('-DHAVE_LIBSYSTEMD=1', language: 'c')
  deps += libsystemd
endif

executable(
  'robot-wm',
  sources + proto_headers,
  dependencies: deps,
  include_directories: include_directories('src'),
  install: true,
)

executable(
  'blanc-splash',
  files('src/blanc_splash.c'),
  dependencies: [libdrm],
  install: true,
)
