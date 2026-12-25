project('sg-compositor', 'c',
  version: '0.2.0+sg1',
  license: 'MIT',
  meson_version: '>=0.58.1',
  default_options: [
    'c_std=c11',
    'warning_level=2',
    'werror=true',
  ],
)

add_project_arguments(
  [
    '-DWLR_USE_UNSTABLE',
    '-Wundef',
    '-Wno-unused-parameter',
  ],
  language: 'c',
)

# sg-compositor: test builds' pen (test/pen-gate.sh), never in a package
if get_option('test-tablet')
  add_project_arguments('-DSG_TEST_TABLET', language : 'c')
endif

if get_option('buildtype').startswith('debug')
  add_project_arguments('-DDEBUG', language : 'c')
endif

cc = meson.get_compiler('c')

is_freebsd = host_machine.system().startswith('freebsd')
if is_freebsd
  add_project_arguments(
    [
      '-Wno-format-extra-args',
      '-Wno-gnu-zero-variadic-macro-arguments',
    ],
    language: 'c'
  )
endif

wlroots        = dependency('wlroots-0.18', fallback: ['wlroots', 'wlroots'])
wayland_protos = dependency('wayland-protocols', version: '>=1.14')
wayland_server = dependency('wayland-server')
# sg-compositor: title bars' text (decor.c), and their icons (_NET_WM_ICON)
freetype       = dependency('freetype2')
xcb            = dependency('xcb')
# sg-compositor: shaped windows in the stacking order (stack.c)
xcb_shape      = dependency('xcb-shape')
threads        = dependency('threads')
xkbcommon      = dependency('xkbcommon')
libdrm         = dependency('libdrm')
# sg-compositor: a pen's bus (built in or a USB tablet), seat.c
libinput       = dependency('libinput')
# sg-compositor: Magnifier's inverted colours on GL (magnifier.c)
egl            = dependency('egl')
glesv2         = dependency('glesv2')
pixman         = dependency('pixman-1')
math           = cc.find_library('m')

wl_protocol_dir = wayland_protos.get_variable('pkgdatadir')
wayland_scanner = find_program('wayland-scanner')
wayland_scanner_server = generator(
  wayland_scanner,
  output: '@BASENAME@-protocol.h',
  arguments: ['server-header', '@INPUT@', '@OUTPUT@'],
)

server_protocols = [
  [wl_protocol_dir, 'stable/xdg-shell/xdg-shell.xml'],
  # sg-compositor: a pen's pressure and tilt to programs (wlr_tablet_v2.h)
  [wl_protocol_dir, 'stable/tablet/tablet-v2.xml'],
  # sg-compositor: not in wayland-protocols; vendored from wlroots (MIT).
  [meson.current_source_dir(), 'protocol/wlr-output-power-management-unstable-v1.xml'],
  # screen capture for everyone, secure screens blanked (public_capture.c)
  [meson.current_source_dir(), 'protocol/wlr-screencopy-unstable-v1.xml'],
]

server_protos_headers = []

foreach p : server_protocols
  xml = join_paths(p)
  server_protos_headers += wayland_scanner_server.process(xml)
endforeach

# public_capture.c implements screencopy itself: its interfaces, not only the header
wayland_scanner_code = generator(
  wayland_scanner,
  output: '@BASENAME@-protocol.c',
  arguments: ['private-code', '@INPUT@', '@OUTPUT@'],
)
server_protos_headers += wayland_scanner_code.process('protocol/wlr-screencopy-unstable-v1.xml')

server_protos = declare_dependency(
  sources: server_protos_headers,
)

have_xwayland = wlroots.get_variable(pkgconfig: 'have_xwayland', internal: 'have_xwayland') == 'true'

version = '@0@'.format(meson.project_version())
git = find_program('git', native: true, required: false)
if git.found()
  git_commit = run_command([git, 'rev-parse', '--short', 'HEAD'], check: false)
  git_branch = run_command([git, 'rev-parse', '--abbrev-ref', 'HEAD'], check: false)
  if git_commit.returncode() == 0 and git_branch.returncode() == 0
    version = '@0@-@1@ (branch \'@2@\')'.format(
      meson.project_version(),
      git_commit.stdout().strip(),
      git_branch.stdout().strip(),
    )
  endif
endif

conf_data = configuration_data()
conf_data.set10('CAGE_HAS_XWAYLAND', have_xwayland)
conf_data.set_quoted('CAGE_VERSION', version)

scdoc = dependency('scdoc', version: '>=1.9.2', native: true, required: get_option('man-pages'))
if scdoc.found()
  scdoc_prog = find_program(scdoc.get_variable('scdoc'), native: true)
  sh = find_program('sh', native: true)
  mandir = get_option('mandir')
  man_files = [
    'cage.1.scd'
  ]
  foreach filename : man_files
    topic = filename.split('.')[-3].split('/')[-1]
    section = filename.split('.')[-2]
    output = '@0@.@1@'.format(topic, section)

    custom_target(
      output,
      input: filename,
      output: output,
      command: [
        sh, '-c', '@0@ < @INPUT@ > @1@'.format(scdoc_prog.full_path(), output)
      ],
      install: true,
      install_dir: '@0@/man@1@'.format(mandir, section)
    )
  endforeach
endif

cage_sources = [
  'accessx.c',
  'backdrop.c',
  'basicdisplay.c',
  'lock.c',
  'secure_backdrop.c',
  'magnifier.c',
  'capture_border.c',
  'osd.c',
  'public_capture.c',
  'elevated.c',
  'session_x11.c',
  'wayland_app.c',
  'cage.c',
  'idle_inhibit_v1.c',
  'output.c',
  'mode_memory.c',
  'recover.c',
  'seat.c',
  'view.c',
  'xdg_shell.c',
  'syncobj.c',
]

cage_headers = [
  'backdrop.h',
  'basicdisplay.h',
  'basicdisplay_proto.h',
  configure_file(input: 'config.h.in',
                 output: 'config.h',
                 configuration: conf_data),
  'elevated.h',
  'public_capture.h',
  'idle_inhibit_v1.h',
  'magnifier.h',
  'osd.h',
  'output.h',
  'mode_memory.h',
  'recover.h',
  'seat.h',
  'server.h',
  'view.h',
  'xdg_shell.h',
  'wayland_app.h',
  'syncobj.h',
]

if conf_data.get('CAGE_HAS_XWAYLAND', 0) == 1
  cage_sources += ['xwayland.c', 'decor.c', 'stack.c']
  cage_headers += ['xwayland.h', 'decor.h']
endif

executable(
  meson.project_name(),
  cage_sources + cage_headers,
  dependencies: [
    server_protos,
    wayland_server,
    wlroots,
    xkbcommon,
    libdrm,
    libinput,
    freetype,
    xcb,
    xcb_shape,
    threads,
    egl,
    glesv2,
    pixman,
    math,
  ],
  install: true,
)

# sg-basic-displayd: the Basic Display Adapter's framebuffer owner (root,
# socket-activated): a compositor with no GPU driver draws through it.
executable(
  'sg-basic-displayd',
  'sg-basic-displayd.c',
  dependencies: [dependency('libsystemd')],
  install: true,
  install_dir: get_option('libexecdir') / 'stained-glass',
)

# sg-deskcomp: the Wine desktop's own compositing manager (an X client --
# drop shadows, real alpha and window effects for the Windows programs'
# windows, which are all children of Wine's one desktop window).
executable(
  'sg-deskcomp',
  'sg-deskcomp.c',
  c_args: ['-D_GNU_SOURCE'],
  dependencies: [
    dependency('x11'),
    dependency('xcomposite'),
    dependency('xdamage'),
    dependency('xfixes'),
    dependency('xrender'),
    dependency('xext'),
    math,
  ],
  install: true,
  install_dir: get_option('libexecdir') / 'stained-glass',
)

summary = [
  '',
  'Cage @0@'.format(version),
  '',
  '    xwayland: @0@'.format(have_xwayland),
  ''
]
message('\n'.join(summary))
