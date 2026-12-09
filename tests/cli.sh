#!/bin/sh
# --help and --version work without a display.
set -eu
bin=${1:?missing binary path}
out=$(env -u DISPLAY "$bin" --version)
case "$out" in
  "lunduke-video-editor "*) ;;
  *) echo "cli: unexpected --version output: $out" >&2; exit 1 ;;
esac
env -u DISPLAY "$bin" --help | grep -q '^Usage: lunduke-video-editor'
if env -u DISPLAY "$bin" --bogus >/dev/null 2>&1; then
  echo "cli: --bogus should fail" >&2
  exit 1
fi
exit 0
