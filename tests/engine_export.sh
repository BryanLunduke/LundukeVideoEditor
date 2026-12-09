#!/bin/sh
# The engine spike end to end, no display needed:
# samples -> export through the filter graph -> streams -> preview matches export.
set -eu
spike=${1:?missing lve-spike path}
dir=$(mktemp -d "${TMPDIR:-/tmp}/lve-engine-test.XXXXXX")
cleanup() { rm -rf "$dir"; }
trap cleanup EXIT

"$spike" samples "$dir" --seconds 4
"$spike" export "$dir" "$dir/out.mp4" --length 6

# H.264 video + AAC audio, about 6 s long. Read with lve-spike's own decoder.
"$spike" compare "$dir" "$dir/out.mp4" --length 6 --min-psnr 30
"$spike" graph "$dir" 3 | grep -q overlay
size=$(stat -c %s "$dir/out.mp4")
[ "$size" -gt 100000 ] || { echo "engine_export: output too small ($size)" >&2; exit 1; }
if command -v ffprobe >/dev/null 2>&1; then
  ffprobe -v error -show_entries stream=codec_name -of csv=p=0 "$dir/out.mp4" | sort | tr '\n' ' ' | grep -q 'aac h264'
  dur=$(ffprobe -v error -show_entries format=duration -of csv=p=0 "$dir/out.mp4")
  awk -v d="$dur" 'BEGIN { exit !(d > 5.8 && d < 6.3) }' || { echo "engine_export: duration $dur" >&2; exit 1; }
fi
exit 0
