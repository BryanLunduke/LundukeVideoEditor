# Engine spike: results and go/no-go

Branch `engine-spike`, 2026-12-08 (CT). The question from `docs/PROPOSAL.md` 3.5: can FFmpeg's own libraries plus
our own timeline carry the editor, or do we need GStreamer Editing Services (GES)?

**Call: GO.** Every gate that can be tested on a software-only machine passed with room to spare. GES is not needed.
Two things still have to be checked on real hardware before v0.1 depends on them (see "Not covered" below): sound
output with the audio clock driving the preview, and GL upload on the Dell XPS 13's Intel GPU.

## What the spike does

One path, end to end, with no GStreamer, MLT, libmpv or Qt:

| Piece | Where | How |
|---|---|---|
| Timeline model | `src/engine/timeline.*` | Tracks (Video, Overlay, Audio) and clips with `in`/`out`/`start`. Linked video/audio pairs move, trim and split together; `unlink()` lets each side trim and move alone (the sample project uses it for a J-cut). Overlap is refused. Unit-tested in `tests/test_timeline.cpp`. |
| Decode | `src/engine/media.*` | libavformat/libavcodec. A video source returns the frame shown at a source time, decoding forward when close and seeking when far. An audio source resamples to 48 kHz stereo float (libswresample). |
| Composite | `src/engine/compositor.*` | Each timeline segment is compiled into one **libavfilter graph**: a buffer source per layer, `scale`, opacity (`lut`), an `overlay` chain bottom to top, `format` at the end. Graphs are cached per segment and rebuilt after an edit. |
| Overlays | `src/engine/overlay_render.*` | Text is drawn with pango-cairo (title + subtitle, box, accent bar, shadow); the image overlay is a PNG through cairo. Both enter the graph as BGRA layers. |
| Audio mix | `src/engine/audio_mixer.*` | `abuffer` per audio track → `volume` → `amix` → `aformat` → `abuffersink`. Clip volume is applied while filling a track; track volume changes live with `avfilter_graph_send_command`. |
| Export | `src/engine/exporter.*`, `writer.*` | The **same** Compositor (scale 1.0, yuv420p out) and AudioMixer, into libx264 + AAC in MP4. |
| Live preview | `src/preview/*` | A worker thread renders through the Compositor (scale 1.0 Full or 0.5 Half, optional proxies) and hands the newest RGBA frame to a `Gtk::GLArea` (libepoxy, as in Lunduke Video). Play follows a clock and skips frames it cannot make; a scrub always wins. A plain timeline view scrubs by click and drag. |
| Proxies | `src/engine/samples.cpp` | `make_proxy()` decodes a source and writes a 960x540 all-intra H.264 copy. |
| CLI | `src/spike/lve_spike.cpp` | `lve-spike samples / export / frame / compare / bench / graph`. |

The sample project (`lve::sample_project`) is 30 s at 1920x1080, 30 fps:

```
T2 Titles   two pango-cairo lower thirds
T1 Logo     PNG logo, 90 % opacity, the whole length
V2 Video 2  picture-in-picture from sample B, a third of the width
V1 Video 1  sample A, then sample B
A1 Audio 1  A and B sound, unlinked: A ends 1.2 s early, B starts 1.2 s early (J-cut)
A2 Music    generated music, track volume 35 %
```

All media is generated with FFmpeg's test sources (`gradients`, `testsrc2`, `sine`, `aevalsrc`), with a running
timecode burned in so a wrong seek shows. Camera-like grain makes the 1080p files about **52 to 58 Mbit/s**, close to a
mirrorless camera's 50 Mbit/s mode, with a 2 s GOP. That is a heavy case on purpose.

## How to run it

```sh
CXX=g++ meson setup build --buildtype=release
meson compile -C build
meson test -C build                       # includes engine_export: samples -> export -> compare
./build/lve-spike samples /tmp/lve --seconds 20
./build/lve-spike export  /tmp/lve /tmp/lve/out.mp4
./build/lve-spike compare /tmp/lve /tmp/lve/out.mp4
./build/lve-spike bench   /tmp/lve
./build/lunduke-video-editor --spike /tmp/lve --quality half --play
./build/lunduke-video-editor --spike /tmp/lve --bench /tmp/lve/gui-bench.txt   # scripted, then quits
```

`LVE_DECODER_THREADS` and `LVE_X264_THREADS` override the thread counts (0 = FFmpeg picks) for memory tests.

## Measured

Test machine: the dev box, 8 shared vCPUs (Intel Xeon), **no GPU**: GL is Mesa llvmpipe on Xvfb, so every GL number here
is software rendering. FFmpeg 7.1.5 from Debian trixie, the same libraries LCOS ships. "x" means times faster than
real time.

### Preview, in the GUI (request to pixels on screen)

| Test | Result |
|---|---|
| Play, **Full** (1920x1080), real-time clock | **29.4 fps shown**, 29.8 rendered, 2 frames skipped in 8 s |
| Play, **Half** (960x540), real-time clock | **29.8 fps shown**, 29.8 rendered, 2 skipped in 8 s |
| Play, Half + proxies, real-time clock | 30.0 fps shown, 0 skipped |
| Play as fast as possible, Full | 154 fps rendered by the engine; 52 fps reach the screen (llvmpipe upload is the limit) |
| Play as fast as possible, Half | 162 fps rendered; 50 fps shown |
| Scrub, random jumps, Full, original files | median **277 ms**, p95 472 ms, max 529 ms |
| Scrub, random jumps, Half, original files | median **175 ms**, p95 381 ms, max 429 ms |
| Scrub, random jumps, Half + **proxies** | median **7 ms**, p95 18 ms, max 24 ms |
| Edit PiP opacity (graph rebuild) to screen, Half | median **17 ms**, p95 25 ms (under one 33 ms frame) |

### Engine only (`lve-spike bench`, no display)

| Test | Result |
|---|---|
| Render every frame of the 30 s project, Full | 155 fps (frame median 4.2 ms, p95 16 ms) |
| Same, Half | 159 fps (decode at full size dominates, so Half alone barely helps) |
| Same, Half + proxies | 1477 fps |
| Scrub, 60 random jumps, original files | median 161 ms, p95 417 ms |
| Scrub, small drag steps both ways, original files | median 111 ms, p95 380 ms |
| Scrub, random jumps, proxies | median 2 ms, p95 17 ms |
| Two-track audio mix through the graph | 317x real time; live track volume command works |
| **Export** 30 s, H.264 `veryfast` CRF 20 + AAC 192k | **10.1 s = 2.98x real time** (2.8x to 3.0x over runs) |
| Export, same project with light (non-grain) sources | 5.4 s = 5.6x real time |
| Export vs preview, same frames, lossless export (CRF 0) | 99 dB at 4 of 6 frames (bit-identical), 62 dB at the other 2 |
| Export vs preview, CRF 20 | 37 to 41 dB (H.264 loss on heavy grain) |
| Making a 960x540 all-intra proxy | 9x real time per 1080p file |

### Memory (resident set)

| Process | RSS |
|---|---|
| GUI, Half + proxies, playing the project | 250 to 285 MB |
| GUI, Half, original files | 495 MB (peak 560) |
| GUI, Full, original files | 610 MB (peak 655) |
| Export, default threads | 850 to 885 MB peak |
| Export, 2 decoder + 2 x264 threads | 465 MB peak (0.95x real time) |

Almost all of it is thread buffers: one H.264 decoder per visible clip with FFmpeg's default frame threads, and x264's
frame threads and look-ahead. It scales with the thread count, not with project length.

## Against the gates in PROPOSAL.md 3.5

| Gate | Result |
|---|---|
| 1. 1080p30, two layers plus text, plays at Half without sustained dropped frames | **Pass**: 29.8 fps, 2 frames skipped in 8 s, also at Full (29.4). The "without audio glitches" half is **not tested**: the spike has no sound output. |
| 2. Scrubbing a proxied clip responds in under 100 ms | **Pass**: 7 ms median, 24 ms worst, measured to the screen. |
| 3. A frame exported from the timeline matches the preview frame | **Pass**: lossless export is bit-identical at 4 of 6 checked frames and 62 dB at the rest. `tests/engine_export.sh` checks it on every build. |
| 4. Dragging an effect slider updates the preview within one frame | **Pass**: 17 ms median, 25 ms p95 from the edit to the screen, including a full graph rebuild. |

### Package

The `.deb` built from this branch (`dpkg-buildpackage -b`, all 5 tests passing in the build) is a 330 KB binary. Its
`shlibs` dependencies (libavcodec61, libavfilter10, libavformat61, libavutil59, libswscale8, libswresample5, libepoxy0,
gtkmm-3 and friends) are **all already on the 110-06 image**: 0 new packages. `lve-spike` is not installed.

## Blockers

None found.

## Not covered, and what to do about it

1. **Sound output and the audio clock.** The box has no sound device, so the preview runs on the wall clock and the
   mixer is only exercised by export and the bench (where it runs at 317x real time). v0.1 work item 1: play the mix
   through PulseAudio (`libpulse`, already on the ISO), make the device clock the master, and test A/V sync on the
   XPS 13.
2. **Real GPU.** All GL here is llvmpipe. On the XPS 13 the upload should be far cheaper; VA-API decode/encode was not
   tried (planned for v0.2). AMD is still untested, as before.
3. **Scrubbing heavy long-GOP files without proxies** takes 110 to 280 ms. That is expected and is why background
   proxies are in the plan; the spike shows proxies fix it completely. Drag-scrub on originals should show the
   nearest keyframe first and refine (v0.1).
4. **Memory.** Cap decoder threads per clip (2 to 4 while previewing several layers) and close decoders for clips far
   from the playhead (the spike already closes them outside a 3 s window). Target: under 400 MB for a normal Half
   preview session.
5. **Not in the spike at all:** the `.lve` file, effects beyond opacity, transitions, keyframes, undo. These are
   ordinary v0.1 work on top of the same graph builder and do not change the go/no-go call.

## Would GES be needed?

No. The two things GES would have bought us, a compositing graph and a shared preview/export path, are covered by
libavfilter at 0 MB of new packages. The remaining work (audio clock, proxies, memory caps) is ours to write either way.

## Screenshots

`docs/spike/` (Xvfb with the LCOS theme, icons and wallpaper from the 110-06 image; llvmpipe GL):

- `01-preview-full-playing.png`: Full quality, playing at 30 fps: PiP, logo and title over sample A.
- `02-preview-half-proxies-playing.png`: Half quality from proxies, playing, second title over sample B.
- `03-preview-live-edit-scrub.png`: paused and scrubbing by drag while the PiP opacity (47 %) and the title text were
  changed live.
