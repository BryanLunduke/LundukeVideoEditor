#!/bin/sh
# Build lunduke-video-editor_<debian-version>_amd64.deb into packaging/debs/ (repo-local).
# The package version is taken from debian/changelog (dpkg-parsechangelog -S Version).
#
# Build-Depends for this script (it is not a dpkg-buildpackage source package):
# meson, ninja-build, g++, pkg-config, libgtkmm-3.0-dev, libavformat-dev,
# libavcodec-dev, libavfilter-dev, libavutil-dev, libswscale-dev,
# libswresample-dev, libavdevice-dev, libglib2.0-dev, libepoxy-dev, dpkg-dev,
# plus xvfb and xauth.
set -eu

# Match the other LCOS apps: a package build has a display available. If the
# caller did not provide one (including `xvfb-run -a packaging/build-deb.sh`),
# start Xvfb instead of nesting another server.
if [ -z "${DISPLAY:-}" ]; then
  if ! command -v xvfb-run >/dev/null 2>&1; then
    echo "packaging/build-deb.sh: DISPLAY is unset and xvfb-run is not installed (need xvfb and xauth)" >&2
    exit 1
  fi
  exec xvfb-run -a "$0" "$@"
fi

# Some images point c++ at clang. This package is built with g++.
if [ -z "${CXX:-}" ]; then
  if command -v c++ >/dev/null 2>&1 && c++ --version 2>&1 | head -n 1 | grep -qi clang; then
    if command -v g++ >/dev/null 2>&1; then
      export CXX=g++
    fi
  fi
fi

ROOT="$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)"
# A private temp directory. Do not delete $ROOT/build; that is a developer's
# meson tree, and `rm -rf` of it is not safe.
BUILD="$(mktemp -d "${TMPDIR:-/tmp}/lunduke-video-editor-build.XXXXXX")"
cleanup() {
  rm -rf "$BUILD"
}
trap cleanup EXIT

cd "$ROOT"

VERSION="$(dpkg-parsechangelog -S Version)"
PKGNAME="lunduke-video-editor_${VERSION}_amd64"
DEST="$ROOT/packaging/src/lunduke-video-editor"
DEB_DIR="$ROOT/packaging/debs"

# hardening=+all: BIND_NOW (-Wl,-z,now in LDFLAGS) and FORTIFY
# (-D_FORTIFY_SOURCE in CPPFLAGS). Meson reads these from the environment.
export DEB_BUILD_MAINT_OPTIONS="hardening=+all"
# -fno-ident keeps the .comment section out of the binary (lintian
# binary-has-unneeded-section).
export CFLAGS="$(dpkg-buildflags --get CFLAGS) -fno-ident"
export CXXFLAGS="$(dpkg-buildflags --get CXXFLAGS) -fno-ident"
export CPPFLAGS="$(dpkg-buildflags --get CPPFLAGS)"
# --no-undefined catches missing symbols in our objects. Transitive system
# libraries pulled in by libavdevice (libcaca and friends) may still have
# unresolved ncurses symbols, so allow those shared-library leftovers.
export LDFLAGS="$(dpkg-buildflags --get LDFLAGS) -Wl,--no-undefined -Wl,--allow-shlib-undefined"

meson setup "$BUILD" --prefix=/usr --buildtype=release -Dstrip=true
meson compile -C "$BUILD"
meson test -C "$BUILD" --print-errorlogs

rm -rf "$DEST"
meson install -C "$BUILD" --destdir "$DEST"

if [ -f "$DEST/usr/bin/lunduke-video-editor" ]; then
  strip --remove-section=.comment "$DEST/usr/bin/lunduke-video-editor"
fi
# Debian man pages are shipped compressed. meson installs the raw page.
if [ -d "$DEST/usr/share/man" ]; then
  find "$DEST/usr/share/man" -type f ! -name '*.gz' -exec gzip -9n {} +
fi

mkdir -p "$DEST/usr/share/doc/lunduke-video-editor"
cp "$ROOT/debian/copyright" "$DEST/usr/share/doc/lunduke-video-editor/copyright"
gzip -9n -c "$ROOT/debian/changelog" > "$DEST/usr/share/doc/lunduke-video-editor/changelog.Debian.gz"
chmod 0644 "$DEST/usr/share/doc/lunduke-video-editor/copyright" \
  "$DEST/usr/share/doc/lunduke-video-editor/changelog.Debian.gz"

mkdir -p "$DEST/debian"
cp "$ROOT/debian/control" "$DEST/debian/control"

# dpkg-shlibdeps needs debian/control in cwd.
SHLIBS="$(
  cd "$DEST"
  dpkg-shlibdeps --ignore-missing-info -O \
    -e usr/bin/lunduke-video-editor
)"
# shlibs:Depends=foo, bar
SHLIBS_DEPS="${SHLIBS#shlibs:Depends=}"

# Installed-Size is KiB.
SIZE="$(du -sk "$DEST/usr" | awk '{print $1}')"

mkdir -p "$DEST/DEBIAN"
cat > "$DEST/DEBIAN/control" << CTRL
Package: lunduke-video-editor
Version: ${VERSION}
Section: video
Priority: optional
Architecture: amd64
Installed-Size: ${SIZE}
Maintainer: LCOS <lcos@lunduke.com>
Homepage: https://lunduke.com
Depends: ${SHLIBS_DEPS}, librsvg2-common, desktop-file-utils, gtk-update-icon-cache, shared-mime-info
Description: Lunduke Video Editor, a simple GTK 3 video editor for LCOS
 Lunduke Video Editor is a simple, fast non-linear video editor for the
 XLibre desktop. It uses GTK 3 and FFmpeg's libraries, with no Qt.
 .
 Video, overlay and audio tracks; linked audio and video that can be
 unlinked and trimmed on their own; split, trim, ripple delete, snapping
 and markers; text and image overlays edited on the preview; live video
 and audio effects with a crossfade; background proxies; and one-dialog
 export with presets. Clip speed, freeze frames, keyframes, captions and
 voice-over recording. Projects are saved as .lve files with autosave and
 crash recovery.
CTRL

cat > "$DEST/DEBIAN/postinst" << 'POST'
#!/bin/sh
set -e
if [ "$1" = "configure" ]; then
  if command -v update-desktop-database >/dev/null 2>&1; then
    update-desktop-database -q /usr/share/applications >/dev/null 2>&1 || true
  fi
  if command -v gtk-update-icon-cache >/dev/null 2>&1; then
    gtk-update-icon-cache -q /usr/share/icons/hicolor >/dev/null 2>&1 || true
  fi
  if command -v update-mime-database >/dev/null 2>&1; then
    update-mime-database /usr/share/mime >/dev/null 2>&1 || true
  fi
fi
exit 0
POST
# Removal: drop our MIME type from the database too.
cat > "$DEST/DEBIAN/postrm" << 'POSTRM'
#!/bin/sh
set -e
if [ "$1" = "remove" ] || [ "$1" = "purge" ]; then
  if command -v update-mime-database >/dev/null 2>&1; then
    update-mime-database /usr/share/mime >/dev/null 2>&1 || true
  fi
  if command -v update-desktop-database >/dev/null 2>&1; then
    update-desktop-database -q /usr/share/applications >/dev/null 2>&1 || true
  fi
fi
exit 0
POSTRM
chmod 0755 "$DEST/DEBIAN/postrm"
chmod 0755 "$DEST/DEBIAN/postinst"

(
  cd "$DEST"
  find usr -type f -print0 | sort -z | xargs -0 md5sum > DEBIAN/md5sums
)

rm -rf "$DEST/debian"

mkdir -p "$DEB_DIR"
fakeroot dpkg-deb --root-owner-group --build "$DEST" "$DEB_DIR/${PKGNAME}.deb"

echo "built $DEB_DIR/${PKGNAME}.deb"
