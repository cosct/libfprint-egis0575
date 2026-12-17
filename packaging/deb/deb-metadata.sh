#!/bin/sh
# Sourced by build-deb.sh and test-metadata.sh with VER and DEBARCH set.
# Carry the bundled libfprint base in the version, and match the distribution's
# epoch in both Version and Provides. The artifact filename stays epoch-free.
LFVER=1.94.100
FULLVER="$LFVER+egis0575.$VER"
DEBVER="1:$FULLVER-1"
PROVIDESVER="1:$LFVER"
DEBFILE="libfprint-egis0575_${FULLVER}-1_${DEBARCH}.deb"

write_deb_control() {
  cat <<EOF
Package: libfprint-egis0575
Version: $DEBVER
Section: libs
Priority: optional
Architecture: $DEBARCH
Maintainer: cosct <cosct@outlook.com>
Depends: libc6, libglib2.0-0, libgusb2 | libgusb2a, libpixman-1-0, libusb-1.0-0, libgudev-1.0-0, libssl3 | libssl3t64
Provides: libfprint-2-2 (= $PROVIDESVER)
Conflicts: libfprint-2-2, libfprint-2-dev
Replaces: libfprint-2-2, libfprint-2-dev
Description: libfprint with the experimental EgisTec EH575 (1c7a:0575) driver
 libfprint plus the egis0575 press-snapshot driver with a Windows-engine
 matcher port, for the EgisTec EH575 (1c7a:0575) fingerprint sensor.
 Replaces the distribution libfprint-2-2 for devices that need this driver.
EOF
}
