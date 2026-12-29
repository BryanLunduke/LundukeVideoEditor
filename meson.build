project(
  'lunduke-video-editor',
  'cpp',
  version: '1.1.0',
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

# The engine: FFmpeg's libraries (already on the LCOS image through libmpv)
# plus pango-cairo for text overlays. No GStreamer, no MLT, no Qt.
av_deps = [
  dependency('libavformat'),
  dependency('libavcodec'),
  dependency('libavfilter'),
  dependency('libavutil'),
  dependency('libswscale'),
  dependency('libswresample'),
]
pangocairo_dep = dependency('pangocairo')
glib_dep = dependency('glib-2.0')
# Sound output for the preview goes through libavdevice's PulseAudio output
# (PipeWire's pulse server on LCOS). libavdevice also pulls in system shared
# libraries whose own unresolved symbols must not fail a --no-undefined link
# of our objects.
avdevice_dep = declare_dependency(
  dependencies: dependency('libavdevice'),
  link_args: ['-Wl,--allow-shlib-undefined'],
)
epoxy_dep = dependency('epoxy')
thread_dep = dependency('threads')

engine_lib = static_library(
  'lve-engine',
  files(
    'src/engine/timeline.cpp',
    'src/engine/effects.cpp',
    'src/engine/history.cpp',
    'src/engine/project_io.cpp',
    'src/engine/analyzer.cpp',
    'src/engine/media.cpp',
    'src/engine/frame_cache.cpp',
    'src/engine/overlay_render.cpp',
    'src/engine/captions.cpp',
    'src/engine/compositor.cpp',
    'src/engine/audio_mixer.cpp',
    'src/engine/audio_sync.cpp',
    'src/engine/interchange.cpp',
    'src/engine/nested.cpp',
    'src/engine/writer.cpp',
    'src/engine/exporter.cpp',
    'src/engine/export_queue.cpp',
    'src/engine/tracker.cpp',
    'src/engine/samples.cpp',
    'src/engine/colour.cpp',
    'src/engine/grade.cpp',
    'src/engine/conform.cpp',
    'src/engine/loudness.cpp',
    'src/engine/scopes.cpp',
    'src/engine/shuttle_audio.cpp',
    'src/engine/stabilize.cpp',
  ),
  dependencies: [av_deps, pangocairo_dep, glib_dep, thread_dep],
)
engine_dep = declare_dependency(
  link_with: engine_lib,
  dependencies: [av_deps, pangocairo_dep, glib_dep, thread_dep],
)

# Engine spike CLI: sample media, export, preview-vs-export compare, bench.
# A development tool; not installed.
lve_spike = executable(
  'lve-spike',
  files('src/spike/lve_spike.cpp'),
  dependencies: [engine_dep],
  install: false,
)

icon_installed = join_paths(get_option('prefix'), get_option('datadir'), 'icons/hicolor/128x128/apps/org.lunduke.LundukeVideoEditor.png')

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
    'src/editor.cpp',
    'src/preview/audio_output.cpp',
    'src/preview/source_sound.cpp',
    'src/preview/recorder.cpp',
    'src/preview/preview_engine.cpp',
    'src/preview/preview_area.cpp',
    'src/ui/timeline_view.cpp',
    'src/ui/media_bin.cpp',
    'src/ui/inspector.cpp',
    'src/ui/colour_panel.cpp',
    'src/ui/preview_panel.cpp',
    'src/ui/export_dialog.cpp',
    'src/ui/scopes_window.cpp',
    'src/ui/source_monitor.cpp',
    'src/ui/theme.cpp',
    'src/ui/glyphs.cpp',
    'src/ui/widgets.cpp',
    'src/ui/render_util.cpp',
  ),
  dependencies: [gtkmm_dep, gdk_x11_dep, engine_dep, avdevice_dep, epoxy_dep, thread_dep],
  cpp_args: app_cpp_args,
  install: true,
)

test_launch = executable(
  'test_launch',
  files('tests/test_launch.cpp'),
  install: false,
)
test('launch', test_launch)

test_timeline = executable(
  'test_timeline',
  files('tests/test_timeline.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('timeline', test_timeline)

# Copy, cut, paste, duplicate and multi-select moves and deletes.
test_clipboard = executable(
  'test_clipboard',
  files('tests/test_clipboard.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('clipboard', test_clipboard)

# Camera rotation flags (portrait phone video) are honoured.
test_rotation = executable(
  'test_rotation',
  files('tests/test_rotation.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('rotation', test_rotation, timeout: 120)

# Fit vs Fill (crop to fill, no bars).
test_fill = executable(
  'test_fill',
  files('tests/test_fill.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('fill', test_fill, timeout: 120)

# Relink missing media; remove media from the bin.
test_relink = executable(
  'test_relink',
  files('tests/test_relink.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('relink', test_relink, timeout: 120)

# Clip speed (pitch kept) and freeze frames.
test_speed = executable(
  'test_speed',
  files('tests/test_speed.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('speed', test_speed, timeout: 180)

# Keyframes: opacity, position, zoom, volume.
test_keyframes = executable(
  'test_keyframes',
  files('tests/test_keyframes.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('keyframes', test_keyframes, timeout: 180)

# Transitions from a clip trimmed to the end of its file.
test_transition_tail = executable(
  'test_transition_tail',
  files('tests/test_transition_tail.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('transition_tail', test_transition_tail, timeout: 120)

# Projects from 0.1 and 0.2 still open.
test_compat = executable(
  'test_compat',
  files('tests/test_compat.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('compat', test_compat, args: [meson.current_source_dir() / 'tests' / 'data'])

# Captions: .srt in and out, drawing, burn-in.
test_captions = executable(
  'test_captions',
  files('tests/test_captions.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('captions', test_captions, timeout: 120)

# Voice-over recording (from FFmpeg's lavfi test source, not a microphone).
test_recorder = executable(
  'test_recorder',
  files('tests/test_recorder.cpp', 'src/preview/recorder.cpp'),
  dependencies: [engine_dep, avdevice_dep, thread_dep],
  install: false,
)
test('recorder', test_recorder, timeout: 60)

test_history = executable(
  'test_history',
  files('tests/test_history.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('history', test_history)

# Preview frame clock: no lag or drift over an hour (review-1 B3).
test_frame_clock = executable(
  'test_frame_clock',
  files('tests/test_frame_clock.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('frame_clock', test_frame_clock)

# review-1 hardening: Writer open failure (B4), text size bounds and
# render_text cleanup (B6), huge clip times (B7). Most useful under ASan.
test_hardening = executable(
  'test_hardening',
  files('tests/test_hardening.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('hardening', test_hardening, timeout: 120)

# Esc during a drag: back to the state before the drag, no undo step.
test_drag_cancel = executable(
  'test_drag_cancel',
  files('tests/test_drag_cancel.cpp', 'src/editor.cpp'),
  dependencies: [gtkmm_dep, engine_dep],
  install: false,
)
test('drag_cancel', test_drag_cancel)

# Undo back to the saved state is clean again (review-1 U5).
test_saved_state = executable(
  'test_saved_state',
  files('tests/test_saved_state.cpp', 'src/editor.cpp'),
  dependencies: [gtkmm_dep, engine_dep],
  install: false,
)
test('saved_state', test_saved_state)

# Playhead timecode bubble vs marker flags.
test_bubble_place = executable(
  'test_bubble_place',
  files('tests/test_bubble_place.cpp'),
  install: false,
)
test('bubble_place', test_bubble_place)


test_project_io = executable(
  'test_project_io',
  files('tests/test_project_io.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('project_io', test_project_io)

# Crossfade, dips, wipe and slide: the model and real pixels.
test_transitions = executable(
  'test_transitions',
  files('tests/test_transitions.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('transitions', test_transitions, timeout: 300, is_parallel: false)

# Headless export through the presets, cancel, audio only and WebM.
# FW1: colour ramps and tags through the compositor and export.
test_colour = executable(
  'test_colour',
  files('tests/test_colour.cpp'),
  dependencies: [engine_dep, dependency('cairo')],
  install: false,
)
test('colour', test_colour, timeout: 300)

# FW4: 10-bit ramps through the compositor and export.
test_10bit = executable(
  'test_10bit',
  files('tests/test_10bit.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('10bit', test_10bit, timeout: 300)

# FW2: interpret footage overrides.
test_interpret = executable(
  'test_interpret',
  files('tests/test_interpret.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('interpret', test_interpret, timeout: 120)

# PW1 / PW2: LUTs and the colour grade.
test_grade = executable(
  'test_grade',
  files('tests/test_grade.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('grade', test_grade, timeout: 300)

# FW3: mastering and hand-off export formats.
test_formats = executable(
  'test_formats',
  files('tests/test_formats.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('formats', test_formats, timeout: 300)

# PW4: loudness measurement and normalisation.
test_loudness = executable(
  'test_loudness',
  files('tests/test_loudness.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('loudness', test_loudness, timeout: 300)

# PW3: scopes and exposure overlays.
test_scopes = executable(
  'test_scopes',
  files('tests/test_scopes.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('scopes', test_scopes, timeout: 60)

# PF1: proxies.
test_proxies = executable(
  'test_proxies',
  files('tests/test_proxies.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('proxies', test_proxies, timeout: 300)

# FW10: sound stays locked on speed changes.
test_speed_sync = executable(
  'test_speed_sync',
  files('tests/test_speed_sync.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('speed-sync', test_speed_sync, timeout: 300)

test_export = executable(
  'test_export',
  files('tests/test_export.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('export', test_export, timeout: 600, is_parallel: false)

# End to end without a GUI: generate 4 s samples, export a 6 s project
# through the graph, check the streams, and compare export with preview.
test(
  'engine_export',
  find_program('tests/engine_export.sh'),
  args: [lve_spike.full_path()],
  timeout: 300,
  is_parallel: false,
)

test(
  'cli',
  find_program('tests/cli.sh'),
  args: [lunduke_video_editor.full_path()],
)

test(
  'headless_export',
  find_program('tests/headless_export.sh'),
  args: [lunduke_video_editor.full_path(), lve_spike.full_path()],
  timeout: 300,
  is_parallel: false,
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

# App icon: hicolor PNGs are authoritative (same as Lunduke Paint and Lunduke
# Edit). No scalable SVG: GTK prefers SVG over PNG and would ignore the
# hand-tuned 16/24/32 px drawings. Sources live in data/icons/source/.
app_icon_sizes = ['16', '24', '32', '48', '64', '128', '256']
foreach size : app_icon_sizes
  install_data(
    'data/icons/hicolor/' + size + 'x' + size + '/apps/org.lunduke.LundukeVideoEditor.png',
    install_dir: join_paths(get_option('datadir'), 'icons/hicolor/' + size + 'x' + size + '/apps'),
  )
endforeach

install_data(
  'data/org.lunduke.LundukeVideoEditor.mime.xml',
  rename: 'org.lunduke.LundukeVideoEditor.xml',
  install_dir: join_paths(get_option('datadir'), 'mime/packages'),
)

install_man('data/lunduke-video-editor.1')

# FW11: frame-rate and interlace conform.
test_conform = executable(
  'test_conform',
  files('tests/test_conform.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('conform', test_conform, timeout: 300)

# Fix 6: the optical-flow render in parallel stretches matches one render.
test_conform_flow = executable(
  'test_conform_flow',
  files('tests/test_conform_flow.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('conform_flow', test_conform_flow, timeout: 300)

# Perf round 1 (items 8, 9): recent-frame cache and seek preroll skipping.
test_frame_cache = executable(
  'test_frame_cache',
  files('tests/test_frame_cache.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('frame_cache', test_frame_cache, timeout: 120)

# Perf round 1 (item 1): keyframe-only thumbnails and the waveform lane.
test_key_thumbs = executable(
  'test_key_thumbs',
  files('tests/test_key_thumbs.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('key_thumbs', test_key_thumbs, timeout: 120)

# Perf round 1 (item 3): parallel export matches the single render loop.
test_parallel_export = executable(
  'test_parallel_export',
  files('tests/test_parallel_export.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('parallel_export', test_parallel_export, timeout: 600, is_parallel: false)

# Perf round 1 (item 4): value edits keep the graph (filter commands).
test_graph_commands = executable(
  'test_graph_commands',
  files('tests/test_graph_commands.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('graph_commands', test_graph_commands, timeout: 120)

# Confirmed 1.1.0 test-pass regressions.
test_audit_pass = executable(
  'test_audit_pass',
  files('tests/test_audit_pass.cpp', 'src/editor.cpp'),
  dependencies: [gtkmm_dep, engine_dep],
  install: false,
)
test('audit_pass', test_audit_pass, timeout: 180)

# Perf round 1 (item 15): hardware encode preset and its x264 fallback.
test_hw_encode = executable(
  'test_hw_encode',
  files('tests/test_hw_encode.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('hw_encode', test_hw_encode, timeout: 300)

# Perf round 2: cache, refine, ranges, fallbacks, undo sharing.
test_perf_round2 = executable(
  'test_perf_round2',
  files('tests/test_perf_round2.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('perf_round2', test_perf_round2, timeout: 180)

# Perf round 3: fast composite path, title cache, 2-worker export.
test_perf_round3 = executable(
  'test_perf_round3',
  files('tests/test_perf_round3.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('perf_round3', test_perf_round3, timeout: 180)

# Perf round 4: GOP cache, Half fast path, smart-copy export.
test_perf_round4 = executable(
  'test_perf_round4',
  files('tests/test_perf_round4.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('perf_round4', test_perf_round4, timeout: 180)

# Perf round 5A: LRU caches, track-sharing copies, timeline and gallery UI.
test_perf_round5a = executable(
  'test_perf_round5a',
  files(
    'tests/test_perf_round5a.cpp',
    'src/editor.cpp',
    'src/preview/audio_output.cpp',
    'src/preview/preview_engine.cpp',
    'src/ui/timeline_view.cpp',
    'src/ui/inspector.cpp',
    'src/ui/colour_panel.cpp',
    'src/ui/widgets.cpp',
    'src/ui/glyphs.cpp',
    'src/ui/theme.cpp',
    'src/ui/render_util.cpp',
  ),
  dependencies: [gtkmm_dep, gdk_x11_dep, engine_dep, avdevice_dep, epoxy_dep, thread_dep],
  install: false,
)
test('perf_round5a', find_program('xvfb-run'),
  args: ['-a', '-s', '-screen 0 1600x1000x24', test_perf_round5a.full_path()],
  depends: test_perf_round5a, timeout: 90)

# Perf round 5B: GPU 3D LUT grade, blur fill, NV12 upload, audio mix.
test_perf_round5b = executable(
  'test_perf_round5b',
  files('tests/test_perf_round5b.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('perf_round5b', test_perf_round5b, timeout: 180)

# Perf round 5C: wider smart-copy, AAC passthrough, partial smart rendering.
test_perf_round5c = executable(
  'test_perf_round5c',
  files('tests/test_perf_round5c.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('perf_round5c', test_perf_round5c, timeout: 300)

# Perf round 6A: scoped analyzer updates, batched import, async thumbs.
test_perf_round6a = executable(
  'test_perf_round6a',
  files(
    'tests/test_perf_round6a.cpp',
    'src/editor.cpp',
    'src/preview/audio_output.cpp',
    'src/preview/preview_engine.cpp',
    'src/preview/preview_area.cpp',
    'src/ui/timeline_view.cpp',
    'src/ui/media_bin.cpp',
    'src/ui/inspector.cpp',
    'src/ui/colour_panel.cpp',
    'src/ui/preview_panel.cpp',
    'src/ui/widgets.cpp',
    'src/ui/glyphs.cpp',
    'src/ui/theme.cpp',
    'src/ui/render_util.cpp',
  ),
  dependencies: [gtkmm_dep, gdk_x11_dep, engine_dep, avdevice_dep, epoxy_dep, thread_dep],
  install: false,
)
test('perf_round6a', find_program('xvfb-run'),
  args: ['-a', '-s', '-screen 0 1600x1000x24', test_perf_round6a.full_path()],
  depends: test_perf_round6a, timeout: 120)

# Perf round 6B: background stabilize, reverse GOP, shuttle audio, preroll graphs.
test_perf_round6b = executable(
  'test_perf_round6b',
  files(
    'tests/test_perf_round6b.cpp',
    'src/editor.cpp',
    'src/preview/audio_output.cpp',
    'src/preview/preview_engine.cpp',
    'src/preview/preview_area.cpp',
    'src/ui/timeline_view.cpp',
    'src/ui/media_bin.cpp',
    'src/ui/inspector.cpp',
    'src/ui/colour_panel.cpp',
    'src/ui/preview_panel.cpp',
    'src/ui/widgets.cpp',
    'src/ui/glyphs.cpp',
    'src/ui/theme.cpp',
    'src/ui/render_util.cpp',
  ),
  dependencies: [gtkmm_dep, gdk_x11_dep, engine_dep, avdevice_dep, epoxy_dep, thread_dep],
  install: false,
)
test('perf_round6b', find_program('xvfb-run'),
  args: ['-a', '-s', '-screen 0 1600x1000x24', test_perf_round6b.full_path()],
  depends: test_perf_round6b, timeout: 180)

# Perf round 6C: segment smart render, in-memory export LUT, pyramid tracker,
# optical-flow background conform.
test_perf_round6c = executable(
  'test_perf_round6c',
  files(
    'tests/test_perf_round6c.cpp',
    'src/editor.cpp',
    'src/preview/audio_output.cpp',
    'src/preview/preview_engine.cpp',
    'src/preview/preview_area.cpp',
    'src/ui/timeline_view.cpp',
    'src/ui/media_bin.cpp',
    'src/ui/inspector.cpp',
    'src/ui/colour_panel.cpp',
    'src/ui/preview_panel.cpp',
    'src/ui/widgets.cpp',
    'src/ui/glyphs.cpp',
    'src/ui/theme.cpp',
    'src/ui/render_util.cpp',
  ),
  dependencies: [gtkmm_dep, gdk_x11_dep, engine_dep, avdevice_dep, epoxy_dep, thread_dep],
  install: false,
)
test('perf_round6c', find_program('xvfb-run'),
  args: ['-a', '-s', '-screen 0 1600x1000x24', test_perf_round6c.full_path()],
  depends: test_perf_round6c, timeout: 240)

# Perf round 7A: mixed-grade single decode, YUV LUT, loudness smart-copy,
# chroma/CRT fast paths, auto 1-worker probe reuse, timeline body cache.
test_perf_round7a = executable(
  'test_perf_round7a',
  files(
    'tests/test_perf_round7a.cpp',
    'src/editor.cpp',
    'src/preview/audio_output.cpp',
    'src/preview/preview_engine.cpp',
    'src/preview/preview_area.cpp',
    'src/ui/timeline_view.cpp',
    'src/ui/media_bin.cpp',
    'src/ui/inspector.cpp',
    'src/ui/colour_panel.cpp',
    'src/ui/preview_panel.cpp',
    'src/ui/widgets.cpp',
    'src/ui/glyphs.cpp',
    'src/ui/theme.cpp',
    'src/ui/render_util.cpp',
  ),
  dependencies: [gtkmm_dep, gdk_x11_dep, engine_dep, avdevice_dep, epoxy_dep, thread_dep],
  install: false,
)
test('perf_round7a', find_program('xvfb-run'),
  args: ['-a', '-s', '-screen 0 1600x1000x24', test_perf_round7a.full_path()],
  depends: test_perf_round7a, timeout: 240)

# Post-Round-7A audit fixes: chroma eligibility, YUV LUT bands, export cancel,
# timeline scroll bodies, loudness_after, and related regressions.
test_round7a_fixes = executable(
  'test_round7a_fixes',
  files(
    'tests/test_round7a_fixes.cpp',
    'src/editor.cpp',
    'src/preview/audio_output.cpp',
    'src/preview/preview_engine.cpp',
    'src/preview/preview_area.cpp',
    'src/ui/timeline_view.cpp',
    'src/ui/media_bin.cpp',
    'src/ui/inspector.cpp',
    'src/ui/colour_panel.cpp',
    'src/ui/preview_panel.cpp',
    'src/ui/widgets.cpp',
    'src/ui/glyphs.cpp',
    'src/ui/theme.cpp',
    'src/ui/render_util.cpp',
  ),
  dependencies: [gtkmm_dep, gdk_x11_dep, engine_dep, avdevice_dep, epoxy_dep, thread_dep],
  install: false,
)
test('round7a_fixes', find_program('xvfb-run'),
  args: ['-a', '-s', '-screen 0 800x600x24', test_round7a_fixes.full_path()],
  depends: test_round7a_fixes, timeout: 300)

bench_perf_round5c = executable(
  'bench_perf_round5c',
  files('tests/bench_perf_round5c.cpp'),
  dependencies: [engine_dep],
  build_by_default: false,
  install: false,
)

bench_perf_round5b = executable(
  'bench_perf_round5b',
  files(
    'tests/bench_perf_round5b.cpp',
    'src/preview/preview_area.cpp',
  ),
  dependencies: [gtkmm_dep, gdk_x11_dep, engine_dep, epoxy_dep, thread_dep],
  build_by_default: false,
  install: false,
)

bench_perf_round5a = executable(
  'bench_perf_round5a',
  files(
    'tests/bench_perf_round5a.cpp',
    'src/editor.cpp',
    'src/main_window.cpp',
    'src/preview/audio_output.cpp',
    'src/preview/source_sound.cpp',
    'src/preview/recorder.cpp',
    'src/preview/preview_engine.cpp',
    'src/preview/preview_area.cpp',
    'src/ui/timeline_view.cpp',
    'src/ui/media_bin.cpp',
    'src/ui/inspector.cpp',
    'src/ui/colour_panel.cpp',
    'src/ui/preview_panel.cpp',
    'src/ui/export_dialog.cpp',
    'src/ui/scopes_window.cpp',
    'src/ui/source_monitor.cpp',
    'src/ui/theme.cpp',
    'src/ui/glyphs.cpp',
    'src/ui/widgets.cpp',
    'src/ui/render_util.cpp',
  ),
  dependencies: [gtkmm_dep, gdk_x11_dep, engine_dep, avdevice_dep, epoxy_dep, thread_dep],
  cpp_args: app_cpp_args,
  build_by_default: false,
  install: false,
)

# Perf round 2: off-thread autosave and import probing.
test_offthread = executable(
  'test_offthread',
  files('tests/test_offthread.cpp', 'src/editor.cpp'),
  dependencies: [gtkmm_dep, engine_dep],
  install: false,
)
test('offthread', test_offthread, timeout: 60)

# FW7: roll, slip and slide.
test_trim_edits = executable(
  'test_trim_edits',
  files('tests/test_trim_edits.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('trim_edits', test_trim_edits)

# FW9: dual-system sound sync.
test_audio_sync = executable(
  'test_audio_sync',
  files('tests/test_audio_sync.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('audio_sync', test_audio_sync, timeout: 120)

# FW5: EDL / FCPXML / OTIO.
test_interchange = executable(
  'test_interchange',
  files('tests/test_interchange.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('interchange', test_interchange, timeout: 60)
# Read back by OpenTimelineIO when it is installed (skipped otherwise).
test('interchange_otio', find_program('python3'),
  args: [files('tests/interchange_otio.py'), test_interchange.full_path()],
  depends: test_interchange, timeout: 60)

# FW6: three-point editing and replace clip.
test_three_point = executable(
  'test_three_point',
  files('tests/test_three_point.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('three_point', test_three_point)

# FW8: sequences and nesting.
test_sequences = executable(
  'test_sequences',
  files('tests/test_sequences.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('sequences', test_sequences, timeout: 120)

# 1.1.0-4 adversarial QA regressions.
test_qa_1104 = executable(
  'test_qa_1104',
  files('tests/test_qa_1104.cpp', 'src/editor.cpp'),
  dependencies: [gtkmm_dep, engine_dep],
  install: false,
)
test('qa_1104', test_qa_1104, timeout: 180)

# 1.1.0-5 nested caps, EDL numbers, LUT overwrite protection.
test_qa_1105 = executable(
  'test_qa_1105',
  files('tests/test_qa_1105.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('qa_1105', test_qa_1105, timeout: 180)

# 1.1.0-6: inspector pages fit without horizontal scrolling.
test_qa_1106 = executable(
  'test_qa_1106',
  files(
    'tests/test_qa_1106.cpp',
    'src/editor.cpp',
    'src/main_window.cpp',
    'src/preview/audio_output.cpp',
    'src/preview/source_sound.cpp',
    'src/preview/recorder.cpp',
    'src/preview/preview_engine.cpp',
    'src/preview/preview_area.cpp',
    'src/ui/timeline_view.cpp',
    'src/ui/media_bin.cpp',
    'src/ui/inspector.cpp',
    'src/ui/colour_panel.cpp',
    'src/ui/preview_panel.cpp',
    'src/ui/export_dialog.cpp',
    'src/ui/scopes_window.cpp',
    'src/ui/source_monitor.cpp',
    'src/ui/theme.cpp',
    'src/ui/glyphs.cpp',
    'src/ui/widgets.cpp',
    'src/ui/render_util.cpp',
  ),
  dependencies: [gtkmm_dep, gdk_x11_dep, engine_dep, avdevice_dep, epoxy_dep, thread_dep],
  cpp_args: app_cpp_args,
  install: false,
)
test('qa_1106', find_program('xvfb-run'),
  args: ['-a', '-s', '-screen 0 1600x1000x24', test_qa_1106.full_path()],
  depends: test_qa_1106, timeout: 90)

# Switching sequences is not an undo step.
test_sequence_switch = executable(
  'test_sequence_switch',
  files('tests/test_sequence_switch.cpp', 'src/editor.cpp'),
  dependencies: [gtkmm_dep, engine_dep],
  install: false,
)
test('sequence_switch', test_sequence_switch)

# Phase 2: close a gap, timeline keyframes, undo/redo.
test_phase2 = executable(
  'test_phase2',
  files('tests/test_phase2.cpp', 'src/editor.cpp'),
  dependencies: [gtkmm_dep, engine_dep],
  install: false,
)
test('phase2', test_phase2)

# Phase 2 UI: Simple/Advanced persistence and timeline keyframe commands.
test_phase2_ui = executable(
  'test_phase2_ui',
  files(
    'tests/test_phase2_ui.cpp',
    'src/editor.cpp',
    'src/ui/timeline_view.cpp',
    'src/ui/inspector.cpp',
    'src/ui/colour_panel.cpp',
    'src/ui/widgets.cpp',
    'src/ui/glyphs.cpp',
    'src/ui/theme.cpp',
    'src/ui/render_util.cpp',
  ),
  dependencies: [gtkmm_dep, gdk_x11_dep, engine_dep, epoxy_dep, thread_dep],
  install: false,
)
test('phase2_ui', test_phase2_ui, timeout: 60)

# Phase 3: effects pack, clip audio tools, media bin organisation.
test_phase3 = executable(
  'test_phase3',
  files('tests/test_phase3.cpp', 'src/editor.cpp'),
  dependencies: [gtkmm_dep, engine_dep],
  install: false,
)
test('phase3', test_phase3, timeout: 300, is_parallel: false)

test_phase3_ui = executable(
  'test_phase3_ui',
  files(
    'tests/test_phase3_ui.cpp',
    'src/editor.cpp',
    'src/ui/media_bin.cpp',
    'src/ui/timeline_view.cpp',
    'src/ui/inspector.cpp',
    'src/ui/colour_panel.cpp',
    'src/ui/widgets.cpp',
    'src/ui/glyphs.cpp',
    'src/ui/theme.cpp',
    'src/ui/render_util.cpp',
  ),
  dependencies: [gtkmm_dep, gdk_x11_dep, engine_dep, epoxy_dep, thread_dep],
  install: false,
)
test('phase3_ui', test_phase3_ui, timeout: 60)

# Phase 4: export queue, soft subtitles, chapters, minimap, tracking, credits.
test_phase4 = executable(
  'test_phase4',
  files('tests/test_phase4.cpp', 'src/editor.cpp'),
  dependencies: [gtkmm_dep, engine_dep],
  install: false,
)
test('phase4', test_phase4, timeout: 300, is_parallel: false)

test_phase4_ui = executable(
  'test_phase4_ui',
  files(
    'tests/test_phase4_ui.cpp',
    'src/editor.cpp',
    'src/ui/timeline_view.cpp',
    'src/ui/inspector.cpp',
    'src/ui/colour_panel.cpp',
    'src/ui/widgets.cpp',
    'src/ui/glyphs.cpp',
    'src/ui/theme.cpp',
    'src/ui/render_util.cpp',
  ),
  dependencies: [gtkmm_dep, gdk_x11_dep, engine_dep, epoxy_dep, thread_dep],
  install: false,
)
test('phase4_ui', test_phase4_ui, timeout: 60)

# Audit regressions: queue, loudness, presets, close-gap, stabilize, ducking,
# subtitles, chapters, tracker bake, pending media.
test_audit_fixes = executable(
  'test_audit_fixes',
  files('tests/test_audit_fixes.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('audit_fixes', test_audit_fixes, timeout: 300, is_parallel: false)

test_audit_ui = executable(
  'test_audit_ui',
  files(
    'tests/test_audit_ui.cpp',
    'src/editor.cpp',
    'src/ui/timeline_view.cpp',
    'src/ui/inspector.cpp',
    'src/ui/colour_panel.cpp',
    'src/ui/widgets.cpp',
    'src/ui/glyphs.cpp',
    'src/ui/theme.cpp',
    'src/ui/render_util.cpp',
  ),
  dependencies: [gtkmm_dep, gdk_x11_dep, engine_dep, epoxy_dep, thread_dep],
  install: false,
)
test('audit_ui', test_audit_ui, timeout: 60)

# Round 2 audit: nested cycles, nested overlaps, stabilize PTS, subtitle \N.
test_round2_fixes = executable(
  'test_round2_fixes',
  files('tests/test_round2_fixes.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('round2_fixes', test_round2_fixes, timeout: 300, is_parallel: false)

test_round2_ui = executable(
  'test_round2_ui',
  files(
    'tests/test_round2_ui.cpp',
    'src/editor.cpp',
    'src/main_window.cpp',
    'src/preview/audio_output.cpp',
    'src/preview/source_sound.cpp',
    'src/preview/recorder.cpp',
    'src/preview/preview_engine.cpp',
    'src/preview/preview_area.cpp',
    'src/ui/timeline_view.cpp',
    'src/ui/media_bin.cpp',
    'src/ui/inspector.cpp',
    'src/ui/colour_panel.cpp',
    'src/ui/preview_panel.cpp',
    'src/ui/export_dialog.cpp',
    'src/ui/scopes_window.cpp',
    'src/ui/source_monitor.cpp',
    'src/ui/theme.cpp',
    'src/ui/glyphs.cpp',
    'src/ui/widgets.cpp',
    'src/ui/render_util.cpp',
  ),
  dependencies: [gtkmm_dep, gdk_x11_dep, engine_dep, avdevice_dep, epoxy_dep, thread_dep],
  cpp_args: app_cpp_args,
  install: false,
)
test('round2_ui', find_program('xvfb-run'),
  args: ['-a', '-s', '-screen 0 1600x1000x24', test_round2_ui.full_path()],
  depends: test_round2_ui, timeout: 60)

# Round 3 audit: mixed-grade preview, sequences, ProRes, shuttle, flow, nests,
# export progress, save/load, volume fold, MP4 chapters.
test_round3_fixes = executable(
  'test_round3_fixes',
  files('tests/test_round3_fixes.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('round3_fixes', test_round3_fixes, timeout: 300, is_parallel: false)

test_round3_ui = executable(
  'test_round3_ui',
  files(
    'tests/test_round3_ui.cpp',
    'src/editor.cpp',
    'src/main_window.cpp',
    'src/preview/audio_output.cpp',
    'src/preview/source_sound.cpp',
    'src/preview/recorder.cpp',
    'src/preview/preview_engine.cpp',
    'src/preview/preview_area.cpp',
    'src/ui/timeline_view.cpp',
    'src/ui/media_bin.cpp',
    'src/ui/inspector.cpp',
    'src/ui/colour_panel.cpp',
    'src/ui/preview_panel.cpp',
    'src/ui/export_dialog.cpp',
    'src/ui/scopes_window.cpp',
    'src/ui/source_monitor.cpp',
    'src/ui/theme.cpp',
    'src/ui/glyphs.cpp',
    'src/ui/widgets.cpp',
    'src/ui/render_util.cpp',
  ),
  dependencies: [gtkmm_dep, gdk_x11_dep, engine_dep, avdevice_dep, epoxy_dep, thread_dep],
  cpp_args: app_cpp_args,
  install: false,
)
test('round3_ui', find_program('xvfb-run'),
  args: ['-a', '-s', '-screen 0 1600x1000x24', test_round3_ui.full_path()],
  depends: test_round3_ui, timeout: 60)

# Round 4 audit: tracking cancel, stabilize/flow writers, deshake radius,
# thumbnail cache, clip-body adjacency, timeline scroll, chapters, audio-only.
test_round4_fixes = executable(
  'test_round4_fixes',
  files('tests/test_round4_fixes.cpp'),
  dependencies: [engine_dep],
  install: false,
)
test('round4_fixes', test_round4_fixes, timeout: 300, is_parallel: false)

test_round4_ui = executable(
  'test_round4_ui',
  files(
    'tests/test_round4_ui.cpp',
    'src/editor.cpp',
    'src/main_window.cpp',
    'src/preview/audio_output.cpp',
    'src/preview/source_sound.cpp',
    'src/preview/recorder.cpp',
    'src/preview/preview_engine.cpp',
    'src/preview/preview_area.cpp',
    'src/ui/timeline_view.cpp',
    'src/ui/media_bin.cpp',
    'src/ui/inspector.cpp',
    'src/ui/colour_panel.cpp',
    'src/ui/preview_panel.cpp',
    'src/ui/export_dialog.cpp',
    'src/ui/scopes_window.cpp',
    'src/ui/source_monitor.cpp',
    'src/ui/theme.cpp',
    'src/ui/glyphs.cpp',
    'src/ui/widgets.cpp',
    'src/ui/render_util.cpp',
  ),
  dependencies: [gtkmm_dep, gdk_x11_dep, engine_dep, avdevice_dep, epoxy_dep, thread_dep],
  cpp_args: app_cpp_args,
  install: false,
)
test('round4_ui', find_program('xvfb-run'),
  args: ['-a', '-s', '-screen 0 1600x1000x24', test_round4_ui.full_path()],
  depends: test_round4_ui, timeout: 120)

# Fix 1: source monitor sound (shuttle resampling, the clock the picture follows).
test_source_sound = executable(
  'test_source_sound',
  files('tests/test_source_sound.cpp', 'src/preview/source_sound.cpp', 'src/preview/audio_output.cpp'),
  dependencies: [engine_dep, avdevice_dep, glib_dep, thread_dep],
  install: false,
)
test('source_sound', test_source_sound, timeout: 60)

# Fix 6: optical-flow conform speed (not a test; run by hand).
bench_conform = executable(
  'bench_conform',
  files('tests/bench_conform.cpp'),
  dependencies: [engine_dep],
  build_by_default: false,
  install: false,
)

# Performance round 3: reproducible engine and UI harness (run by hand).
bench_perf_round3 = executable(
  'bench_perf_round3',
  files('tests/bench_perf_round3.cpp'),
  dependencies: [engine_dep],
  build_by_default: false,
  install: false,
)
bench_perf_round3_ui = executable(
  'bench_perf_round3_ui',
  files(
    'tests/bench_perf_round3_ui.cpp',
    'src/editor.cpp',
    'src/main_window.cpp',
    'src/preview/audio_output.cpp',
    'src/preview/source_sound.cpp',
    'src/preview/recorder.cpp',
    'src/preview/preview_engine.cpp',
    'src/preview/preview_area.cpp',
    'src/ui/timeline_view.cpp',
    'src/ui/media_bin.cpp',
    'src/ui/inspector.cpp',
    'src/ui/colour_panel.cpp',
    'src/ui/preview_panel.cpp',
    'src/ui/export_dialog.cpp',
    'src/ui/scopes_window.cpp',
    'src/ui/source_monitor.cpp',
    'src/ui/theme.cpp',
    'src/ui/glyphs.cpp',
    'src/ui/widgets.cpp',
    'src/ui/render_util.cpp',
  ),
  dependencies: [gtkmm_dep, gdk_x11_dep, engine_dep, avdevice_dep, epoxy_dep, thread_dep],
  cpp_args: app_cpp_args,
  build_by_default: false,
  install: false,
)
