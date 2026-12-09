#!/bin/sh
# `lunduke-video-editor --export` renders a saved project with no display.
set -eu
app=${1:?missing app path}
spike=${2:?missing lve-spike path}
dir=$(mktemp -d "${TMPDIR:-/tmp}/lve-headless.XXXXXX")
cleanup() { rm -rf "$dir"; }
trap cleanup EXIT
export LVE_CACHE_DIR="$dir/cache"
"$spike" samples "$dir" --seconds 3
"$spike" save "$dir" "$dir/p.lve" --length 4
env -u DISPLAY "$app" --export "$dir/out.mp4" --preset small-720p "$dir/p.lve"
[ -s "$dir/out.mp4" ] || { echo "headless_export: no output" >&2; exit 1; }
ls -a "$dir" | grep -q partial && { echo "headless_export: temp file left" >&2; exit 1; }
if env -u DISPLAY "$app" --export "$dir/x.mp4" --preset nope "$dir/p.lve" 2>/dev/null; then
  echo "headless_export: bad preset accepted" >&2; exit 1
fi
if command -v ffprobe >/dev/null 2>&1; then
  ffprobe -v error -select_streams v -show_entries stream=width,height -of csv=p=0 "$dir/out.mp4" | grep -q '^1280,720$'
fi
exit 0
