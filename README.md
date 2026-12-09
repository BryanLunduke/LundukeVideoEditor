# Lunduke Video Editor

Lunduke Video Editor is a simple, fast, non-linear video editor for LCOS, the Lunduke Computer Operating System.

It is in the same family as Lunduke Paint and Lunduke Video: C++17, gtkmm-3 (GTK 3, X11 only, on the XLibre X server), Meson, and a Debian package. It does not use Qt. The engine will be FFmpeg's own libraries (libavformat, libavcodec, libavfilter, libswscale, libswresample) with our own timeline, which adds nothing to the LCOS image because those libraries are already on it.

**Status: early development.** The window is the empty Layout A (Classic) frame: media on the left, preview in the middle, inspector on the right, timeline across the bottom. Nothing can be edited or saved yet. The plan, the layout choice and the mockups are in [docs/PROPOSAL.md](docs/PROPOSAL.md).

The engine spike (FFmpeg decode, one libavfilter graph for preview and export, pango-cairo overlays, live GL preview) and its measurements are in [docs/SPIKE.md](docs/SPIKE.md). To try it:

```sh
./build/lve-spike samples /tmp/lve --seconds 20      # generated media, no copyrighted clips
./build/lunduke-video-editor --spike /tmp/lve --play
./build/lve-spike export /tmp/lve /tmp/lve/out.mp4   # same graph, H.264 + AAC
```

Planned for v0.1:

- a non-linear timeline with separate video, overlay and audio tracks; linked audio and video that can be unlinked and trimmed on their own; split, trim, ripple delete and snapping;
- text and image overlays, edited on the preview;
- a live preview of every change;
- video and audio effects;
- one-dialog export with presets (YouTube 1080p, Small/Web 720p, Open formats, Audio only).

License: GPL-3.0-or-later. Copyright 2026 Bryan Lunduke.

## Build

```sh
sudo apt install meson ninja-build g++ pkg-config libgtkmm-3.0-dev libepoxy-dev \
  libavformat-dev libavcodec-dev libavfilter-dev libavutil-dev libswscale-dev libswresample-dev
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
```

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
