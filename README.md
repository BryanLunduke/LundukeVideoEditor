# Lunduke Video Editor

Lunduke Video Editor is a simple, fast, non-linear video editor for LCOS, the Lunduke Computer Operating System.

It is in the same family as Lunduke Paint and Lunduke Video: C++17, gtkmm-3 (GTK 3, X11 only, on the XLibre X server), Meson, and a Debian package. It does not use Qt. The engine is FFmpeg's own libraries (libavformat, libavcodec, libavfilter, libswscale, libswresample, libavdevice) with our own timeline, so it adds nothing to the LCOS image: those libraries are already on it.

**Status: v0.1 (in development, not released).** The window is Layout A (Classic): media on the left, preview in the middle, inspector on the right, timeline across the bottom. The plan and the mockups are in [docs/PROPOSAL.md](docs/PROPOSAL.md); the engine spike and its measurements are in [docs/SPIKE.md](docs/SPIKE.md).

## What v0.1 does

- **Projects:** `.lve` files (plain XML, media paths stored absolute and relative to the project), save and save as, recent files, autosave every minute, crash recovery at the next start, and undo/redo for every edit (300 steps).
- **Media:** import from the dialog, by dragging files onto the window or the timeline, or with the `+` button; a media bin with thumbnails, search, folders, colour labels, favourites, list view and sorting; Titles and Transitions tabs.
- **Timeline:** video, overlay and audio tracks; move, trim, split (`S` or the razor tool), delete, ripple delete (`Shift+Delete`), snapping with a guide (`N` toggles, hold `Shift` to skip), zoom (`+`, `-`, `\` to fit), markers (`M`), In/Out points (`I`, `O`). A minimap strip shows the whole sequence: drag the window to pan, drag an edge to zoom. Keyframe diamonds on a clip can be selected, dragged to retime, added and deleted; `[` and `]` jump to the previous and next keyframe. Right-click a gap to close it. The **Ripple** toggle is labelled and lights up when later clips will shift.
- **Simple / Advanced:** a switcher on the toolbar and in View. Simple keeps cut, trim, titles, music, transitions, effects and Export. Advanced adds colour grading, sequences, scopes and interchange. The choice is remembered, and switching never changes the project.
- **Linked audio and video:** clips keep their sound linked; unlink, detach audio, or `Alt`-drag to trim one side on its own.
- **Tracks:** mute, solo, lock, hide and volume per track; add and remove tracks.
- **Preview:** scrub, frame step (`Left`/`Right`), `Space`, `J`/`K`/`L` shuttle, Full/Half/Quarter quality, level meters, monitor volume, fullscreen (`F11`), and proxies that are made in the background so Half and Quarter stay smooth.
- **Overlays:** text (title and subtitle, font, size, colours, outline, shadow, box, accent bar, animate in/out including Roll and Crawl, presets such as Lower third and Rolling Credits) and images, moved and resized right on the preview with snapping to the centre, the edges and the safe area. Clip > Track Motion follows a subject and bakes the path onto a title or image. The Speed card has Smooth slow motion (Off / Blend / Optical Flow).
- **Effects:** Brightness/Contrast, Colour, Blur, Sharpen, Vignette, Black & White, Sepia, Crop, Fade in/out, Chroma Key, Stabilize, Denoise, Retro CRT and Blurred fill for video; Volume, Fade in/out, Equalizer, Noise reduction, Compressor and Duck under voice for audio; clip pan and one-click normalize; plus a crossfade between clips; each with enable, reset and a Before/After split in the preview.
- **Export:** presets (YouTube 1080p, YouTube 4K, Small/Web 720p, Open formats AV1 + Opus, Archive, Audio only) or custom format, size, frame rate, quality, speed, audio bitrate and loudness normalization (-14 LUFS); whole project or In/Out; progress with time left; Cancel. Save your own presets, queue several exports, or File > Export Again (`Ctrl+Shift+E`). Captions can burn in or ride as a soft subtitle track; markers can be written as chapters. Captions import and export as SRT or WebVTT. The output is written to a temporary file and only replaces an existing file when the export finishes.

License: GPL-3.0-or-later. Copyright 2026 Bryan Lunduke.

## Build

```sh
sudo apt install meson ninja-build g++ pkg-config libgtkmm-3.0-dev libepoxy-dev libglib2.0-dev \
  libavformat-dev libavcodec-dev libavfilter-dev libavutil-dev libswscale-dev libswresample-dev libavdevice-dev
# If `c++` is clang and libstdc++ is not on its link line, use g++.
CXX=g++ meson setup build --prefix=/usr
meson compile -C build
meson test -C build
```

## Run

```sh
./build/lunduke-video-editor
./build/lunduke-video-editor --help
./build/lunduke-video-editor --version
./build/lunduke-video-editor "My Video.lve"

# Export without opening a window
./build/lunduke-video-editor --list-presets
./build/lunduke-video-editor --export out.mp4 --preset youtube-1080p "My Video.lve"
```

The spike tools are still built for engine work: `build/lve-spike samples DIR` makes royalty-free test media, and `--bench FILE PROJECT.lve` runs the scripted preview benchmark.

## Debian package

```sh
packaging/build-deb.sh
```

The `.deb` is written to `packaging/debs/`. The version comes from `debian/changelog`. `dpkg-buildpackage -us -uc -b` also works.

## Names

| Thing | Name |
|---|---|
| Package and binary | `lunduke-video-editor` |
| Application ID | `org.lunduke.LundukeVideoEditor` |
| Project files | `.lve` |
| Window title | Lunduke Video Editor |
