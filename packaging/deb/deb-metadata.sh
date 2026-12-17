#!/bin/sh
# Sourced with VER and DEBARCH; DEB_TARGET selects Debian or native Ubuntu.
# The builder supplies DEB_RUNTIME_DEPENDS from the linked ELF, not SONAME guesses.
# Carry the bundled libfprint base in the version, and match the distribution's
# epoch in both Version and Provides. The artifact filename stays epoch-free.
LFVER=1.94.100
FULLVER="$LFVER+egis0575.$VER"
DEB_REL=1
DEB_GUSB_DEP=libgusb2
case "${DEB_TARGET:-debian}" in
  debian) ;;
  ubuntu26.04) DEB_REL=1ubuntu26.04; DEB_GUSB_DEP=libgusb2a ;;
  *) printf 'unsupported Debian package target\n' >&2; return 1 ;;
esac
DEBVER="1:$FULLVER-$DEB_REL"
PROVIDESVER="1:$LFVER"
DEBFILE="libfprint-egis0575_${FULLVER}-${DEB_REL}_${DEBARCH}.deb"
# The real builder supplies dpkg-shlibdeps output; this fallback is for fixtures.
DEB_DEFAULT_DEPENDS="libc6, libglib2.0-0, $DEB_GUSB_DEP, libpixman-1-0, libusb-1.0-0, libgudev-1.0-0, libssl3 | libssl3t64"

write_deb_control() {
  cat <<EOF
Package: libfprint-egis0575
Version: $DEBVER
Section: libs
Priority: optional
Architecture: $DEBARCH
Maintainer: cosct <cosct@outlook.com>
Depends: ${DEB_RUNTIME_DEPENDS:-$DEB_DEFAULT_DEPENDS}
Provides: libfprint-2-2 (= $PROVIDESVER)
Conflicts: libfprint-2-2, libfprint-2-dev
Replaces: libfprint-2-2, libfprint-2-dev
Description: libfprint with the experimental EgisTec EH575 (1c7a:0575) driver
 libfprint plus the egis0575 press-snapshot driver with a Windows-engine
 matcher port, for the EgisTec EH575 (1c7a:0575) fingerprint sensor.
 Replaces the distribution libfprint-2-2 for devices that need this driver.
EOF
}
