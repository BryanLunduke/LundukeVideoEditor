project(
  'lunduke-video-editor',
  'cpp',
  version: '0.1.0',
  license: 'GPL-3.0-or-later',
  meson_version: '>=0.56.0',
  default_options: [
    'cpp_std=c++17',
    'warning_level=2',
    'werror=false',
  ],
)

# X11 only. LCOS runs the XFCE desktop on the XLibre X server.
gtkmm_dep = dependency('gtkmm-3.0', version: '>=3.24')
gdk_x11_dep = dependency('gdk-x11-3.0')

icon_installed = join_paths(get_option('prefix'), get_option('datadir'), 'icons/hicolor/scalable/apps/org.lunduke.LundukeVideoEditor.svg')

app_cpp_args = [
  '-DLVE_VERSION="@0@"'.format(meson.project_version()),
  '-DLVE_ICON_INSTALLED="@0@"'.format(icon_installed),
]

lunduke_video_editor = executable(
  'lunduke-video-editor',
  files(
    'src/main.cpp',
    'src/application.cpp',
    'src/main_window.cpp',
  ),
  dependencies: [gtkmm_dep, gdk_x11_dep],
  cpp_args: app_cpp_args,
  install: true,
)

test_launch = executable(
  'test_launch',
  files('tests/test_launch.cpp'),
  install: false,
)
test('launch', test_launch)

test(
  'cli',
  find_program('tests/cli.sh'),
  args: [lunduke_video_editor.full_path()],
)

test(
  'no_qt',
  find_program('tests/no_qt.sh'),
  args: [lunduke_video_editor.full_path()],
)

install_data(
  'data/org.lunduke.LundukeVideoEditor.desktop',
  install_dir: join_paths(get_option('datadir'), 'applications'),
)

install_data(
  'data/org.lunduke.LundukeVideoEditor.metainfo.xml',
  install_dir: join_paths(get_option('datadir'), 'metainfo'),
)

install_data(
  'data/icons/hicolor/scalable/apps/org.lunduke.LundukeVideoEditor.svg',
  install_dir: join_paths(get_option('datadir'), 'icons/hicolor/scalable/apps'),
)

install_man('data/lunduke-video-editor.1')
