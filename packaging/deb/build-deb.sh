#!/bin/sh
# Build a .deb of libfprint + the egis0575 driver from a release tag.
#
# Runs inside a Debian container; installs build deps itself:
#   ./build-deb.sh <version> [sha256]   # e.g. ./build-deb.sh 0.2.0 806c0f11...
# For pre-release CI, set EGIS0575_DEB_SOURCE_DIR to a checked-out repository;
# this mode builds that source without downloading a not-yet-published tag.
# Produces libfprint-egis0575_<libfprint-base>+egis0575.<version>-1_${DEBARCH}.deb.
# The optional sha256 is checked against the downloaded tag tarball; passing
# it (from the release notes / AUR PKGBUILD) is strongly recommended.
set -eu

VER="${1:?usage: build-deb.sh <version> [sha256]}"
case "$VER" in
  ''|*[!0123456789.]*) printf 'version must be X.Y.Z\n' >&2; exit 1 ;;
esac
printf '%s' "$VER" | grep -Eq '^[0-9]+\.[0-9]+\.[0-9]+$' || exit 1
TAG="egis0575-v$VER"
# single-repo layout: tag tarballs come from the libfprint-egis0575 repository
# and extract to libfprint-egis0575-<tag>/ with the meson tree in libfprint/
SRC="libfprint-egis0575-$TAG"
OUTPUT_DIR=$PWD
SCRIPT_DIR=$(CDPATH= cd "$(dirname "$0")" && pwd)
BUILD_OS=
if [ -r /etc/os-release ]; then
  BUILD_OS=$(. /etc/os-release; printf '%s:%s' "${ID:-}" "${VERSION_ID:-}")
fi
DEB_TARGET=${EGIS0575_DEB_TARGET:-debian}
if [ -z "${EGIS0575_DEB_TARGET:-}" ] && [ "$BUILD_OS" = ubuntu:26.04 ]; then
  DEB_TARGET=ubuntu26.04
fi
case "$DEB_TARGET" in
  debian) ;;
  ubuntu26.04) [ "$BUILD_OS" = ubuntu:26.04 ] || { printf 'Ubuntu target requires native Ubuntu 26.04\n' >&2; exit 1; } ;;
  *) printf 'unsupported Debian package target\n' >&2; exit 1 ;;
esac
SOURCE_LIBFPRINT=
if [ -n "${EGIS0575_DEB_SOURCE_DIR:-}" ]; then
  [ "$#" -eq 1 ] || { printf 'checkout mode does not accept a tarball checksum\n' >&2; exit 1; }
  SOURCE_ROOT=$(CDPATH= cd "$EGIS0575_DEB_SOURCE_DIR" && pwd)
  SOURCE_LIBFPRINT="$SOURCE_ROOT/libfprint"
  [ -f "$SOURCE_LIBFPRINT/meson.build" ] || { printf 'invalid libfprint source directory\n' >&2; exit 1; }
fi

apt-get update -qq
apt-get install -y -qq --no-install-recommends \
  build-essential meson ninja-build ca-certificates curl xz-utils dpkg-dev file \
  libglib2.0-dev libgusb-dev libpixman-1-dev libusb-1.0-0-dev libudev-dev libssl-dev libgudev-1.0-dev

DEBARCH=$(dpkg-architecture -qDEB_HOST_ARCH)
. "$SCRIPT_DIR/deb-metadata.sh"

# Fresh owned directories keep both build modes away from source and old stages.
WORKDIR=$(mktemp -d "${TMPDIR:-/tmp}/egis0575-deb.XXXXXX")
trap 'rm -rf "$WORKDIR"' 0
trap 'exit 1' HUP INT TERM
STAGE="$WORKDIR/stage"
BUILD="$WORKDIR/build"
if [ -z "$SOURCE_LIBFPRINT" ]; then
  mkdir "$WORKDIR/download" "$WORKDIR/source"
  ARCHIVE="$WORKDIR/download/$TAG.tar.gz"
  curl -fsSL --retry 3 -o "$ARCHIVE" "https://github.com/cosct/libfprint-egis0575/archive/refs/tags/$TAG.tar.gz"
  if [ $# -ge 2 ]; then
    printf '%s  %s\n' "$2" "$ARCHIVE" | sha256sum -c -
  else
    echo "warning: no sha256 given as \$2 — the source tarball is UNVERIFIED" >&2
  fi
  tar xf "$ARCHIVE" -C "$WORKDIR/source"
  SOURCE_LIBFPRINT="$WORKDIR/source/$SRC/libfprint"
else
  printf 'Building from checked-out source: %s\n' "$SOURCE_LIBFPRINT"
fi
[ -f "$SOURCE_LIBFPRINT/meson.build" ] || exit 1

meson setup "$BUILD" "$SOURCE_LIBFPRINT" --prefix=/usr -D introspection=false -D doc=false \
  -D installed-tests=false -D gtk-examples=false \
  -D udev_rules_dir=/usr/lib/udev/rules.d \
  -D udev_hwdb=enabled -D udev_hwdb_dir=/usr/lib/udev/hwdb.d
# Install libfprint's hwdb alongside the distribution's fingerprint hwdb.
# EH575 is not marked autosuspend-capable in our list; system rules may differ.
meson compile -C "$BUILD"
if [ -n "${EGIS0575_DEB_SOURCE_DIR:-}" ]; then
  meson test -C "$BUILD" --no-rebuild --suite=unit-tests --print-errorlogs
fi
DESTDIR="$STAGE" meson install -C "$BUILD"

# strip ELF binaries and libraries (matching what makepkg does for the AUR
# package); non-ELF files in the tree are left untouched
find "$STAGE" -type f -exec sh -c 'file -b "$1" | grep -q "^ELF" && strip --strip-unneeded "$1"' _ {} \; || true

# Resolve dependencies from the built ELF, including the actual libgusb ABI.
mkdir -p "$WORKDIR/debian"
cat > "$WORKDIR/debian/control" <<EOF
Source: libfprint-egis0575
Section: libs
Priority: optional
Maintainer: cosct <cosct@outlook.com>

Package: libfprint-egis0575
Architecture: $DEBARCH
Description: experimental EH575 driver
EOF
LIBRARY=$(find "$STAGE" -type f -name 'libfprint-2.so.*')
[ -n "$LIBRARY" ] && [ -f "$LIBRARY" ] || exit 1
DEB_RUNTIME_DEPENDS=$(CDPATH= cd "$WORKDIR" && dpkg-shlibdeps -O -e"$LIBRARY")
case "$DEB_RUNTIME_DEPENDS" in
  shlibs:Depends=*) DEB_RUNTIME_DEPENDS=${DEB_RUNTIME_DEPENDS#shlibs:Depends=} ;;
  *) printf 'cannot resolve ELF dependencies\n' >&2; exit 1 ;;
esac
[ -n "$DEB_RUNTIME_DEPENDS" ] || exit 1
if [ "$DEB_TARGET" = ubuntu26.04 ]; then
  printf '%s\n' "$DEB_RUNTIME_DEPENDS" | grep -Eq '(^|, *)libgusb2a([ (]|,|$)' || exit 1
fi
printf 'Resolved runtime dependencies: %s\n' "$DEB_RUNTIME_DEPENDS"
mkdir -p "$STAGE"/DEBIAN
write_deb_control > "$STAGE"/DEBIAN/control
# refresh the dynamic-linker cache after install/upgrade/removal
echo "activate-noawait ldconfig" > "$STAGE"/DEBIAN/triggers
# apply the udev rules and rebuild the hwdb database right away (the
# ldconfig trigger alone leaves /etc/udev/hwdb.bin stale until some other
# package happens to refresh it)
cat > "$STAGE"/DEBIAN/postinst <<'EOF'
#!/bin/sh
set -e
udevadm control --reload || true
udevadm hwdb --update || true
EOF
chmod 755 "$STAGE"/DEBIAN/postinst
# removal drops our rules.d/hwdb files; refresh udev state there too
cat > "$STAGE"/DEBIAN/postrm <<'EOF'
#!/bin/sh
set -e
udevadm control --reload || true
udevadm hwdb --update || true
EOF
chmod 755 "$STAGE"/DEBIAN/postrm

dpkg-deb --build --root-owner-group "$STAGE" "$OUTPUT_DIR/$DEBFILE"
echo "built: $DEBFILE"
