#!/bin/sh
# Build a .deb of libfprint + the egis0575 driver from a release tag.
#
# Runs inside a Debian container; installs build deps itself:
#   ./build-deb.sh <version> [sha256]   # e.g. ./build-deb.sh 0.2.0 806c0f11...
# Produces libfprint-egis0575_<libfprint-base>+egis0575.<version>-1_${DEBARCH}.deb.
# The optional sha256 is checked against the downloaded tag tarball; passing
# it (from the release notes / AUR PKGBUILD) is strongly recommended.
set -eu

VER="${1:?usage: build-deb.sh <version> [sha256]}"
TAG="egis0575-v$VER"
# single-repo layout: tag tarballs come from the libfprint-egis0575 repository
# and extract to libfprint-egis0575-<tag>/ with the meson tree in libfprint/
SRC="libfprint-egis0575-$TAG"

apt-get update -qq
apt-get install -y -qq --no-install-recommends \
  build-essential meson ninja-build ca-certificates curl xz-utils dpkg-dev file \
  libglib2.0-dev libgusb-dev libpixman-1-dev libusb-1.0-0-dev libudev-dev libssl-dev libgudev-1.0-dev

DEBARCH=$(dpkg-architecture -qDEB_HOST_ARCH)
. "$(dirname "$0")/deb-metadata.sh"

# start from a clean slate so a local re-run never folds stale stage/ files
# into the package or trips meson setup on an already-configured builddir
rm -rf stage "$SRC" "$TAG.tar.gz"

curl -fsSLO "https://github.com/cosct/libfprint-egis0575/archive/refs/tags/$TAG.tar.gz"
if [ $# -ge 2 ]; then
  echo "$2  $TAG.tar.gz" | sha256sum -c -
else
  echo "warning: no sha256 given as \$2 — the source tarball is UNVERIFIED" >&2
fi
tar xf "$TAG.tar.gz"

meson setup "$SRC/build" "$SRC/libfprint" --prefix=/usr -D introspection=false -D doc=false \
  -D installed-tests=false -D gtk-examples=false \
  -D udev_rules_dir=/usr/lib/udev/rules.d \
  -D udev_hwdb=enabled -D udev_hwdb_dir=/usr/lib/udev/hwdb.d
# Install libfprint's hwdb alongside the distribution's fingerprint hwdb.
# EH575 is not marked autosuspend-capable in our list; system rules may differ.
meson compile -C "$SRC/build"
DESTDIR="$PWD/stage" meson install -C "$SRC/build"

# strip ELF binaries and libraries (matching what makepkg does for the AUR
# package); non-ELF files in the tree are left untouched
find stage -type f -exec sh -c 'file -b "$1" | grep -q "^ELF" && strip --strip-unneeded "$1"' _ {} \; || true

mkdir -p stage/DEBIAN
write_deb_control > stage/DEBIAN/control
# refresh the dynamic-linker cache after install/upgrade/removal
echo "activate-noawait ldconfig" > stage/DEBIAN/triggers
# apply the udev rules and rebuild the hwdb database right away (the
# ldconfig trigger alone leaves /etc/udev/hwdb.bin stale until some other
# package happens to refresh it)
cat > stage/DEBIAN/postinst <<'EOF'
#!/bin/sh
set -e
udevadm control --reload || true
udevadm hwdb --update || true
EOF
chmod 755 stage/DEBIAN/postinst
# removal drops our rules.d/hwdb files; refresh udev state there too
cat > stage/DEBIAN/postrm <<'EOF'
#!/bin/sh
set -e
udevadm control --reload || true
udevadm hwdb --update || true
EOF
chmod 755 stage/DEBIAN/postrm

dpkg-deb --build --root-owner-group stage "$DEBFILE"
echo "built: $DEBFILE"
