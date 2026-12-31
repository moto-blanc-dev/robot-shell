project(
  'robot-linux-compositor',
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
xkbcommon = dependency('xkbcommon')
libdrm = dependency('libdrm')
pixman = dependency('pixman-1')
json_c = dependency('json-c')
libpng = dependency('libpng', required: false)
math_dep = cc.find_library('m', required: false)

wayland_scanner = find_program('wayland-scanner')
wl_protocol_dir = wayland_protos.get_variable('pkgdatadir')

gen_server_header = generator(
  wayland_scanner,
  output: '@BASENAME@-protocol.h',
  arguments: ['server-header', '@INPUT@', '@OUTPUT@'],
)

gen_private_code = generator(
  wayland_scanner,
  output: '@BASENAME@-protocol.c',
  arguments: ['private-code', '@INPUT@', '@OUTPUT@'],
)

proto_files = [
  gen_server_header.process(
    wl_protocol_dir / 'stable/xdg-shell/xdg-shell.xml',
    wl_protocol_dir / 'unstable/text-input/text-input-unstable-v1.xml',
  ),
  gen_private_code.process(
    wl_protocol_dir / 'unstable/text-input/text-input-unstable-v1.xml',
  ),
]

sources = files(
  'src/main.c',
  'src/ipc.c',
  'src/swapchain.c',
  'src/xdg.c',
  'src/xwayland.c',
  'src/input.c',
  'src/ime.c',
  'src/clipboard.c',
  'src/icon.c',
)

deps = [
  wlroots,
  wayland_server,
  xkbcommon,
  libdrm,
  pixman,
  json_c,
  math_dep,
]

if libpng.found()
  add_project_arguments('-DHAVE_LIBPNG=1', language: 'c')
  deps += libpng
endif

xwayland_opt = get_option('xwayland')
have_wlr_xwayland = wlroots.get_variable('have_xwayland', default_value: 'false') == 'true'
if xwayland_opt.enabled() and not have_wlr_xwayland
  error('xwayland option enabled, but wlroots-0.20 was built without XWayland')
endif
if not xwayland_opt.disabled() and have_wlr_xwayland
  xcb = dependency('xcb')
  xcb_ewmh = dependency('xcb-ewmh')
  xcb_icccm = dependency('xcb-icccm')
  add_project_arguments('-DHAVE_XWAYLAND=1', language: 'c')
  deps += [xcb, xcb_ewmh, xcb_icccm]
endif

executable(
  'robot-linux-compositor',
  sources + proto_files,
  dependencies: deps,
  include_directories: include_directories('include', 'src'),
  install: true,
)
