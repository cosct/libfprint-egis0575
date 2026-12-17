#!/bin/sh
# Check the metadata used by build-deb.sh without downloading or building.
# An optional helper path also allows checking the original script's metadata.
set -eu

SCRIPT_DIR=$(CDPATH= cd "$(dirname "$0")" && pwd)
METADATA_SCRIPT="${1:-$SCRIPT_DIR/deb-metadata.sh}"
TMPDIR_TEST=$(mktemp -d)
trap 'rm -rf "$TMPDIR_TEST"' 0
trap 'exit 1' HUP INT TERM
failures=0

assert_equal() {
  if [ "$1" != "$2" ]; then
    printf 'FAIL: %s\n  expected: %s\n  actual:   %s\n' "$3" "$2" "$1" >&2
    failures=$((failures + 1))
  fi
}

assert_field() {
  actual=$(grep "^$1:" "$TMPDIR_TEST/stage/DEBIAN/control" || true)
  assert_equal "$actual" "$1: $2" "$VER/$DEBARCH $1"
}

check_metadata() {
  VER=$1
  DEBARCH=$2
  expected_version=$3
  expected_file=$4
  . "$METADATA_SCRIPT"

  mkdir -p "$TMPDIR_TEST/stage/DEBIAN"
  write_deb_control > "$TMPDIR_TEST/stage/DEBIAN/control"
  assert_field Version "$expected_version"
  assert_field Provides 'libfprint-2-2 (= 1:1.94.100)'
  assert_field Depends 'libc6, libglib2.0-0, libgusb2 | libgusb2a, libpixman-1-0, libusb-1.0-0, libgudev-1.0-0, libssl3 | libssl3t64'
  assert_field Conflicts 'libfprint-2-2, libfprint-2-dev'
  assert_field Replaces 'libfprint-2-2, libfprint-2-dev'
  assert_field Architecture "$DEBARCH"
  assert_equal "$DEBFILE" "$expected_file" "$VER/$DEBARCH epoch-free filename"
  case "$DEBFILE" in
    *.deb) ;;
    *) assert_equal "$DEBFILE" '*.deb' 'release artifact glob' ;;
  esac

  if command -v dpkg >/dev/null 2>&1; then
    version=$(grep '^Version:' "$TMPDIR_TEST/stage/DEBIAN/control")
    version=${version#Version: }
    dpkg --validate-version "$version"
    dpkg --compare-versions "$version" ge '1:1.94.100'
    dpkg --compare-versions "$version" gt '1.94.999-99'
  fi
  if command -v dpkg-deb >/dev/null 2>&1; then
    package="$TMPDIR_TEST/$DEBFILE"
    dpkg-deb --build --root-owner-group "$TMPDIR_TEST/stage" "$package" >/dev/null
    assert_equal "$(dpkg-deb --field "$package" Version)" "$expected_version" 'packaged Version'
    assert_equal "$(dpkg-deb --field "$package" Provides)" 'libfprint-2-2 (= 1:1.94.100)' 'packaged Provides'
  fi
}

check_metadata 0.2.0 amd64 \
  '1:1.94.100+egis0575.0.2.0-1' \
  'libfprint-egis0575_1.94.100+egis0575.0.2.0-1_amd64.deb'
check_metadata 0.2.1 arm64 \
  '1:1.94.100+egis0575.0.2.1-1' \
  'libfprint-egis0575_1.94.100+egis0575.0.2.1-1_arm64.deb'
check_metadata 0.2.5 amd64 \
  '1:1.94.100+egis0575.0.2.5-1' \
  'libfprint-egis0575_1.94.100+egis0575.0.2.5-1_amd64.deb'

if ! command -v dpkg >/dev/null 2>&1; then
  printf 'SKIP: dpkg version validation/comparison (not installed)\n'
fi
if ! command -v dpkg-deb >/dev/null 2>&1; then
  printf 'SKIP: dpkg-deb build/field validation (not installed)\n'
fi
[ "$failures" -eq 0 ] || exit 1
printf 'PASS: generated control fields and epoch-free .deb filenames (3 cases)\n'
