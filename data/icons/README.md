# Lunduke Video Editor application icon

Bob Ross's app icon (timeline: clips on tracks, ruler, neon-green playhead in a steel bezel) as
hicolor PNGs, the same layout as Lunduke Paint and Lunduke Edit:

    data/icons/hicolor/<size>x<size>/apps/org.lunduke.LundukeVideoEditor.png

Sizes shipped: 16, 24, 32, 48, 64, 128, 256 (meson installs every one of them).

- 16, 24 and 32 are separate pixel-aligned drawings (bezel, 2-3 bold clip bars, playhead).
- 48 and 64 are the simplified art (no ruler, a bolder waveform).
- 128 and 256 are the full art.

Do **not** add a scalable app SVG to hicolor: GTK prefers SVG over PNG and would ignore the hand-tuned rasters.

The SVG sources are in data/icons/source/ and are not installed:
org.lunduke.LundukeVideoEditor.svg (full art, 128/256), -48-64.svg (simplified art), and -32/-24/-16.svg (pixel drawings).
