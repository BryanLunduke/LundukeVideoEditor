# Lunduke Video Editor: proposal

Prepared 2026-12-08 (CT) for Bryan Lunduke.

**Status (2026-12-08):** approved. Layout A (Classic); engine is FFmpeg's libraries plus our own timeline in C++17 and
gtkmm-3, with the go/no-go engine spike (section 3.5) first. Names are the defaults in section 7; fonts come from the ISO.

Mockups are in `mockups/` (see section 8). They are throwaway GTK 3 screens run on LCOS 1.1 Beta 1 (110-06), so the theme
(Clearlooks-Phenix), icons (elementary-xfce), title bars (xfwm4 Clearlooks) and wallpaper are the real ones. All the sample
video, text and logo art is generated locally; the numbers on screen are made up.

---

## 1. The short version

- **What:** a simple, fast, non-linear video editor for LCOS. Separate video and audio tracks, text and image overlays,
  live preview, video and audio effects, and a one-dialog export.
- **Same family as Paint and Video:** C++17, gtkmm-3 (GTK 3, X11 only), Meson, Debian package, GPL-3.0-or-later, Bryan
  Lunduke as copyright holder, no Qt.
- **Recommended engine:** FFmpeg's own libraries (libavcodec, libavfilter and friends) with **our** small timeline, rather
  than libmpv, GStreamer Editing Services or MLT. It adds **0 MB** to the LCOS ISO, because every one of those libraries is
  already on it (libmpv pulls them in). GES would add about 105 MB. Debian's MLT would add about 194 MB **and Qt**.
- **Cost of that choice:** more code for us to write and own (the timeline, the playback clock, scrubbing). To keep that
  honest, the first step is a **short go/no-go spike** (section 5) with GES as the fallback.
- **Layout:** three options are mocked up (Classic, Minimal, Paint-style). I'd start with **A, Classic**.
- **v0.1** is a real but small editor (section 5): cut, trim, split, link/unlink audio, text and image overlays, 10 or so
  effects, crossfade, preview, export presets.

---

## 2. What it has to do (from your list)

1. Non-linear editing. 2. Audio tracks editable separately from video tracks. 3. Text overlays and image overlays.
4. Live preview of changes. 5. Video and audio effects. 6. Simple, easy and **fast**. 7. Same language and as many of the
same frameworks as is reasonable as Paint and Video.

"Simple and fast" is the test I applied to every choice below. It is not a Kdenlive clone (see non-goals in section 5).

---

## 3. Tech stack

### 3.1 What we reuse from Paint and Video

I cloned both repos to temporary folders, read their build files, and deleted the clones afterwards.

| | Lunduke Paint | Lunduke Video | Lunduke Video Editor (proposed) |
|---|---|---|---|
| Language | C++17 | C++17 | C++17 |
| UI | gtkmm-3.0 (>= 3.24), cairomm, pangocairo | gtkmm-3.0 | gtkmm-3.0, cairomm, pangocairo |
| Build | Meson (>= 0.56), `warning_level=2` | Meson | Meson |
| Display | X11, GTK theme, no client-side title bars | X11 only (`gdk-x11`), `GtkGLArea` + libepoxy | X11 only, `GtkGLArea` + libepoxy for the preview |
| Media | gdk-pixbuf, libarchive, pugixml | **libmpv** (render API) | **FFmpeg libs** (see 3.2) |
| Packaging | `debian/` + `packaging/build-deb.sh`, xvfb GUI tests | same | same |
| Licence | GPL-3.0-or-later, (c) 2026 Bryan Lunduke | same | same |
| Size | about 26,000 lines | about 5,300 lines | estimate 15,000 to 20,000 lines (between the two) |

Pieces of Paint worth reusing or copying the design of: the **history/undo stack** (and its visible History list), the
**text box renderer** (`raster/text_box.cpp`, pango-cairo, 518 lines; ideal for title overlays), the **crash recovery**,
recent files, preferences and the application skeleton. Pieces of Video: the `GtkGLArea` preview widget, the Debian
packaging, the menu-mnemonic and launch-parser helpers, and the CRT shaders (which could become a "CRT TV" effect).

The one place we depart from Video is the engine. mpv is a *player*; an editor needs an engine that can compose several
tracks. Details next.

### 3.2 Engine options

"Weight" is measured: I simulated `apt install --no-install-recommends` on Debian trixie against the real package list of
LCOS 1.1 Beta 1 (110-06), counting only packages the ISO does not already have. Installed size, uncompressed. For scale, the
installed 110-06 system is about 3.8 GB.

| | **FFmpeg libs + our timeline** | **GStreamer Editing Services (GES)** | **MLT** (what Kdenlive and Shotcut use) | **libmpv** |
|---|---|---|---|---|
| What it is | libavformat/codec/filter/swscale/swresample, used directly | Timeline library on top of GStreamer | Complete editing engine with its own timeline | Player library |
| **New weight on the ISO** | **0 packages, 0 MB** (all already installed because libmpv needs them) | **47 packages, about 105 MB.** `libges` hard-depends on `gstreamer1.0-plugins-bad` (drags in onnxruntime, OpenEXR, zxing and more we don't use). Base and Good plugins are already on the ISO. | **79 packages, about 194 MB.** Debian's `libmlt7` hard-depends on **Qt 5 and Qt 6 libraries**, OpenCV and JACK. | 0 (already there) |
| No Qt | Yes | Yes | **No.** Fails your rule unless we build our own Qt-free MLT package. | Yes |
| Timeline and compositing | We write the timeline; **libavfilter composes the layers** | Provided (clips, tracks, transitions, titles) | Provided | Not a compositor. Plays one source or an EDL list of cuts. |
| Effects | Everything in libavfilter: colour, blur, sharpen, vignette, chroma key, stabilise (vidstab), denoise, crossfade, EQ, noise reduction, compressor, loudness, pitch-keeping speed change. All verified present in Debian's build. | GStreamer elements (good set, more with -bad) | frei0r, ladspa and its own, a very large set | Shaders and filters, but only on playback |
| Live-preview latency | Best control: we decide what to decode and at what size, with proxies and a frame cache | Good, but pipeline state changes and seeks are slow and sometimes surprising | Good (fast engine) | Reload on every edit; no live slider feedback |
| Preview equals export | **Yes: same filter graph for both** | Yes | Yes | No (separate path) |
| Hardware decode/encode | VA-API through libavcodec (Intel iHD driver is on the ISO) | VA plugin lives in `-bad` | Via FFmpeg | Yes (mpv `hwdec`) |
| Licence | Debian FFmpeg is GPL (`--enable-gpl`); fine under GPL-3.0-or-later, same as Video with libmpv | LGPL | LGPL core, GPL modules | GPL-2+ (Debian build) |
| Our code | **Most** (timeline model, scheduling, A/V sync, mixer, scrubbing) | Least engine code, more glue and quirks | Least | Small, but it doesn't solve the problem |
| Verdict | **Recommended** | Best fallback | Only if we build our own Qt-free package | Use at most for a source-clip viewer |

**Why not just reuse libmpv for the preview?** It's very good at playing one file. But a live editor preview needs the
current frame recomputed the instant a slider moves, with layers, overlays and effects. mpv can play an edit list
(`edl://`) and run filter chains, but every edit means rebuilding the playback, scrubbing a multi-track graph is not what it
is built for, and the export would have to be a second, different pipeline, so preview and export could disagree.
I would not use it for the main preview. (mpv also pulls its FFmpeg libraries from the same place, so we lose nothing by
skipping it.) A libmpv "source monitor" for single clips is a possible later nicety, not needed in v0.1.

### 3.3 Measured on this box (a speed sanity check, not a promise)

FFmpeg 7.1.5 from Debian trixie (the same libraries LCOS ships), software only, 8 shared vCPUs, **no GPU** (so VA-API
could not be tested here). All synthetic clips. "x" means times faster than real time.

| Test | Result |
|---|---|
| Decode 1080p30 H.264 | 48x (all cores); 8.6x on a **single** core |
| Decode 4K30 H.264 | about 10x |
| Compose 1080p: two video layers + logo + brightness/contrast/saturation + blur + title text + fade, plus audio mix with EQ | **3.9x** (30 s of video in 7.7 s) |
| Same graph at half-resolution preview | 5.8x |
| Export that composite with x264 `veryfast` + AAC | **5.7x** (30 s in 5.3 s) |
| Jump to a random frame, long-GOP 1080p H.264 (typical camera/screen-recording file) | 300 to 420 ms (about 110 to 150 ms of that is starting the ffmpeg process, which an in-app decoder won't pay) |
| Same jump in a 960x540 all-intra proxy | about 80 ms, nearly all process start-up |
| Proxy file size | 11 MB for a 27 MB source (about 40%) |

What this says: on plain CPUs a two-layer 1080p composite with effects runs several times faster than real time, so a
*live preview at half resolution is comfortably realistic*. The weak spot is **scrubbing long-GOP footage** (camera files and
screen recordings): that is why the plan includes background **proxies** and a frame cache.

### 3.4 Recommended design (plain English)

- The timeline is our own data model (tracks, clips, effects). For any moment, we know which clips are visible.
- For preview, each section of the timeline is turned into an **FFmpeg filter graph** (layers, scaling, opacity, effects,
  crossfades, audio mix). Frames come from decoders (VA-API where it works, software otherwise), go through the graph, and
  are drawn in a `GtkGLArea`, like Video does today.
- **The audio clock is the master clock** (audio plays through PulseAudio via `libpulse`, already on the ISO), and video
  drops frames to keep up rather than letting sound stutter.
- Sliders send changes straight into the running graph where the filter allows (brightness, volume, EQ and so on), so
  dragging is live. Structural edits rebuild only the affected section.
- **Text and image overlays** are rendered with pango-cairo (the same engine Paint uses for text), then fed into the graph
  as extra layers. That gives proper fonts, outlines, shadows and boxes, identical in preview and export.
- **Export** runs the same graph into encoders: x264, x265, SVT-AV1, VP9, Opus, MP3, AAC and FLAC are all on the ISO.
  Intel VA-API encode is a bonus where available.
- **Proxies and cache:** for 4K or long-GOP sources, a small 960x540 all-intra copy is made in the background
  (`~/.cache/lunduke-video-editor/`), used for scrubbing and preview, and never for export.
- **Project file:** a plain XML file (`.lve`, via pugixml, which Paint already uses), pointing at media by path. Autosave
  and crash recovery as in Paint.
- **Build:** Meson, new build-depends are the `-dev` packages `libavformat/avcodec/avfilter/avutil/swscale/swresample-dev`
  (not installed on the dev box yet; plain apt installs), plus `libpulse-dev` and libraries Paint and Video already use.
  Runtime: nothing new on the ISO except possibly the tiny `libpulse-simple0`, or use the libpulse async API that's already
  there. No `libmpv-dev` needed.

### 3.5 Fallback and gates

Before committing to v0.1 we do a **spike** (about a week of work): a bare window that plays a two-clip timeline through the
filter graph. It passes if, on the **Dell XPS 13** (Intel iGPU) and on a software-only machine:
1. 1080p30, two layers plus a text overlay, plays at half-res preview without audio glitches or sustained dropped frames;
2. scrubbing a proxied clip responds in under 100 ms;
3. a frame exported from the timeline matches the preview frame (same filter graph);
4. dragging an effect slider updates the preview within one frame.

If it misses, fall back to **GES** (about 105 MB more on the ISO, much less engine code) and re-plan. Same UI, same project
format, different engine behind a thin `Engine` interface, which is how Video already isolates libmpv.

---

## 4. UI and workflow

All shown in the mockups. Defaults: project size and frame rate come from the first clip (1920x1080, 30 fps), changeable.

### 4.1 Main window options

| | Layout | Strengths | Weaknesses |
|---|---|---|---|
| **A. Classic** (`01`) | Media bin left, preview centre, inspector right (Clip / Text / Effects tabs), full-width timeline. | Familiar to anyone who has used an editor. Everything visible. All the detail shots use it. | Most panels; busiest. |
| **B. Minimal** (`02`) | Big preview, timeline, one toolbar, one context bar for the selected clip. No side panels; Import, Text, Image and Effects open from the toolbar. | Fewest controls, biggest preview, quickest to learn. | Hidden panels mean more clicks for heavy projects. |
| **C. Paint-style** (`03`) | Tool column on the left (Select, Razor, Ripple, Slip, Text, Image, Zoom, Hand), preview, right-hand panels (Media, Inspector, History, Effects) like Paint's Layers and History. | Feels like the rest of LCOS. Visible undo history. | Smaller preview; the tool column duplicates the timeline toolbar. |

My pick for v0.1 is **A**. B could later become a "simple mode" of the same program.

### 4.2 Timeline model

- **Tracks:** Titles (T1), Video 2 (overlays), Video 1 (main), Audio 1 (dialogue), Audio 2 (music). Add more of each
  (up to 4 video and 4 audio in v0.1). Each track can be hidden/muted, soloed and locked, and has its own volume.
  Higher video tracks sit on top.
- **Clips:** a source, an in point and out point, a position, and a list of effects. Clips on Video 1 can have gaps
  (black and silence).
- **Linked and unlinked:** dropping a video that has sound puts a video clip on V1 and its audio on A1, **linked**. Move,
  split and delete act on both. **Unlink** (Ctrl+L) or **Alt-drag** to edit audio alone; **Detach audio** moves it to a new
  track. If audio and video drift apart, the audio clip shows a red offset badge (for example "-1.2 s", a J-cut or L-cut).
  Selecting one clip dashes the outline of its linked partner. (Mockup `05`, items 1 and 2.)
- **Trimming:** drag a clip edge. With ripple on (or Shift-drag) later clips close the gap. Roll and slip trims come later.
- **Splitting:** `S` at the playhead (all linked clips), or the Razor tool.
- **Snapping:** on by default (`N`). Clips snap to the playhead, other clips' edges, markers and in/out points. A magenta
  guide shows what it snapped to. (Mockup `05`, item 5.)
- **Ripple:** a toggle. Delete leaves a gap; Shift+Delete (ripple delete) closes it.
- **Transitions:** v0.1 has **crossfade** (picture and sound together); drag its edge to lengthen it. (Mockup `05`, item 3.)
- **Audio volume:** a line on each audio clip with drag-able points, so you can duck music under speech by hand. (Item 4.)
- **Keys:** Space play/pause, J/K/L shuttle, S split, Del delete, Shift+Del ripple delete, I/O in and out, M marker,
  N snapping, `\` zoom to fit, Ctrl+Z / Shift+Ctrl+Z undo/redo. Unlimited undo, with the history list visible in layout C.

### 4.3 Overlays (`07`)

- **Text:** a clip on the Titles track. Edit on the preview (drag, resize, safe-area guide) or in the Text tab: text,
  font, size, bold/italic/underline, alignment, colour, outline, drop shadow, a box behind the text with opacity and padding,
  position presets (lower third, centred, top) or custom, and an in/out animation (fade, slide up).
- **Images:** PNG/JPEG/SVG on Video 2 (or any video track): position, scale, rotation, opacity, fade in/out. Transparent
  PNGs (a logo bug) just work.

### 4.4 Effects (`08`, `09`)

Per-clip stack, shown in the Effects tab, each with an on/off tick, reset and remove. A **Live preview** tick and a
**Before / After** split show the result as you drag. **Add effect** lists them by group.

- **Video (v0.1):** Brightness/Contrast, Colour (saturation, hue, warmth), Blur, Sharpen, Vignette, Black & White,
  Fade in/out, Crop, plus Position/Scale/Rotation/Opacity in the Clip tab.
- **Audio (v0.1):** Volume, Fade in/out, 3-band Equalizer, Noise reduction. Loudness normalisation at export.
- **Later:** chroma key, stabilise, denoise, film grain, CRT TV (from Video), compressor/limiter, echo, speed change that
  keeps pitch, keyframes.

### 4.5 Preview

Large preview with timecode, transport, a Full / Half / Quarter quality menu, level meters, volume and fullscreen. It starts
at Half so it stays smooth on modest hardware. The status bar says what it is doing ("half resolution", "GPU
compositing", "proxy media").

### 4.6 Export (`10`, `11`)

One dialog: presets on the left (**YouTube 1080p**, **YouTube 4K**, **Small/Web 720p**, **Open formats** (AV1 + Opus WebM),
**Archive** (high-quality MKV + FLAC), **Audio only**), and a few choices on the right (name, folder, format, size and frame
rate, quality slider, GPU or CPU encoder, audio, loudness normalise, whole project or in-to-out range). A line shows length,
estimated file size and time. Exports run in the background with a progress bar and a Cancel button.

---

## 5. Scope

### MVP, v0.1

- **Project:** new/open/save (`.lve`), autosave and crash recovery, recent files, undo/redo with History.
- **Import:** video, audio and images by dialog or drag-and-drop; media bin with thumbnails and search; normalises
  odd frame rates, rotation and sample rates.
- **Timeline:** tracks as above; drag, trim, split, delete, ripple delete, snapping, zoom, markers; **linked audio and
  video with unlink/detach and independent audio trims**; track mute, solo, lock, hide, volume.
- **Preview:** live composited preview, play/pause/scrub/frame-step, J/K/L, Full/Half/Quarter, audio meters, fullscreen.
- **Overlays:** text and image, edited on the preview.
- **Effects:** the v0.1 lists in 4.4. **Crossfade** transition.
- **Export:** presets (YouTube 1080p, Small/Web 720p, Open formats, Audio only) plus custom settings; x264 and others in
  software; progress and cancel.
- **Packaging:** Meson build, Debian package, desktop file, icon, man page, tests run under xvfb, as Paint and Video.

### Follow-up milestones

| Milestone | Adds |
|---|---|
| **M0 spike** (before v0.1) | The go/no-go test in 3.5. |
| **v0.2** | Background proxies, VA-API decode and encode, speed change (keep pitch), more transitions (dip to black, wipes), YouTube 4K, AV1/WebM presets, keyframes for opacity, position and volume. |
| **v0.3** | Chroma key, stabilise, denoise, CRT effect, compressor/limiter, subtitles (SRT) import and burn-in, chapter markers, title templates. |
| **v0.4** | Roll and slip trims, multi-select and copy/paste across projects, export queue, optional GL compositing, interface polish. |

### Non-goals (to keep it simple)

Multicam, motion tracking, colour-grading scopes and wheels, plugin API, nested sequences, 3D titles, cloud or
collaboration, Wayland or macOS builds.

---

## 6. Risks

1. **We own the engine.** Playback clock, seeking and sync are the classic places editors go wrong. Mitigation: the spike,
   audio-as-master clock, proxies, tests with generated clips, GES fallback.
2. **Scrubbing camera and screen-recording files** (long-GOP) is slow without proxies (measured 300 to 420 ms per jump).
3. **Hardware acceleration varies.** The Intel VA-API driver is on the ISO; I found **no AMD VA driver package** on it, and
   AMD hardware is a known test blind spot. Software paths must be good enough by themselves.
4. **No GPU on the dev box:** VA-API and GL performance can only be checked on real hardware (XPS 13).
5. **Odd media:** variable frame rate phone clips, rotated video, HDR. v0.1 assumes SDR BT.709 and normalises on import.
6. **Memory with 4K and several layers.** Needs a capped frame cache.
7. **Fonts for titles.** The ISO has DejaVu, Liberation and URW fonts; good title fonts may need a small font package.
8. **Scope creep.** The non-goals list is the guard.
9. **Beta isolation:** per the standing rule, packages only go to the `lcos-beta` suite so 1.0.x users see nothing.
10. **Licensing:** Debian's FFmpeg is GPL; our GPL-3.0-or-later app is compatible. No patent-encumbered encoders are
    bundled beyond what Debian already ships on the ISO.

---

## 7. Decisions for you

1. **Engine.**
   (a) FFmpeg libraries + our timeline, with the spike (**recommended**, +0 MB, most code);
   (b) GStreamer Editing Services (+about 105 MB, least code, some quirks);
   (c) our own Qt-free MLT build (best feature set, we maintain a package).
2. **Layout.** A Classic (**recommended**), B Minimal, or C Paint-style. Or A now, B later as a simple mode.
3. **v0.1 scope.** Keep as listed, or drop/add: for example drop audio effects (EQ, noise reduction) from v0.1, or add
   speed change.
4. **Proxy media.** Automatic in the background for 4K and long-GOP files (**recommended**; uses disk, about 40% of the source
   size at 1080p), ask each time, or never.
5. **Hardware encode/decode.** VA-API in v0.2 (**recommended**, after the engine is solid), or in v0.1.
6. **Shipping.** Pre-installed on the ISO (adds only the app, a few MB, since the libraries are already there) or optional
   from Software. And which release: 1.1 or later.
7. **Fonts.** Use what's on the ISO, or add a small title font package.
8. **Names.** Defaults unless you say otherwise: package and binary `lunduke-video-editor`, app ID
   `org.lunduke.LundukeVideoEditor`, project extension `.lve`, window title "Lunduke Video Editor".
9. **Go for the spike?** When you say go, the first push to the repo would be the standard skeleton (LICENSE GPL-3.0,
   README, Meson and Debian files) plus the spike. Nothing is pushed until you do.

---

## 8. Mockups

All in `mockups/`, 1600x1000, with a yellow note under each saying what it shows.

| File | Shows |
|---|---|
| `01-layout-A-classic.png` | Layout A, Classic |
| `02-layout-B-minimal.png` | Layout B, Minimal |
| `03-layout-C-paint-style.png` | Layout C, Paint-style |
| `04-contact-sheet.png` | The three layouts and four detail shots on one sheet |
| `05-detail-timeline.png` | Timeline: separate video and audio tracks, linked pairs, a J-cut offset badge, crossfade, music volume line, snapping |
| `06-detail-timeline-context-menu.png` | Right-click menu on a clip |
| `07-detail-text-overlay.png` | Text overlay editor: on-preview handles plus the Text tab |
| `08-detail-effects.png` | Effects panel with a Before/After split in the preview |
| `09-detail-effects-add-menu.png` | The Add Effect menu |
| `10-detail-export.png` | Export dialog with presets |
| `11-detail-export-progress.png` | Export in progress |

The copies in this repo are reduced to 256 colours to keep them small. The mock screens were throwaway
Python/GTK scripts and are not part of this repo.
