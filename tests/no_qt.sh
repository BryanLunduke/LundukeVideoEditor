#!/bin/sh
# LCOS has no Qt. The binary must not link it.
set -eu
bin=${1:?missing binary path}
if [ ! -f "$bin" ]; then
  echo "no_qt: missing $bin" >&2
  exit 1
fi
if ldd "$bin" | grep -Ei 'libqt|libQt'; then
  echo "no_qt: $bin links Qt" >&2
  exit 1
fi
exit 0
