#!/bin/sh
# Software-only install gate for a disposable Ubuntu 26.04 container.
# Usage: sh packaging/deb/test-ubuntu-install.sh /absolute/path/to/one.deb
# Never run this on a host, or mount USB, D-Bus or fingerprint storage into it.
set -eu

fail ()
{
    printf 'FAIL: %s\n' "$*" >&2
    exit 1
}

PATH=/usr/sbin:/usr/bin:/sbin:/bin
LC_ALL=C
export PATH LC_ALL
unset APT_CONFIG LD_LIBRARY_PATH LD_PRELOAD LD_AUDIT LD_DEBUG LD_DEBUG_OUTPUT

# All three guards precede any APT command or filesystem modification.
[ "$(id -u)" = 0 ] || fail 'requires root inside a disposable container'
[ -f /.dockerenv ] || fail 'requires a disposable Docker container (/.dockerenv)'
[ -r /etc/os-release ] || fail 'cannot identify the container OS'
os_id=
os_version=
while IFS='=' read -r key value; do
    case "$value" in
        \"*\") value=${value#\"}; value=${value%\"} ;;
        \'*\') value=${value#\'}; value=${value%\'} ;;
    esac
    case "$key" in
        ID) os_id=$value ;;
        VERSION_ID) os_version=$value ;;
    esac
done < /etc/os-release
[ "$os_id" = ubuntu ] && [ "$os_version" = 26.04 ] ||
    fail 'requires Ubuntu VERSION_ID=26.04'

[ "$#" -eq 1 ] || fail 'usage: sh test-ubuntu-install.sh /absolute/path/to/one.deb'
deb=$1
case "$deb" in
    /*) ;;
    *) fail 'the .deb path must be absolute' ;;
esac
[ -f "$deb" ] && [ -r "$deb" ] || fail 'the .deb must be a readable file'
for tool in apt-get apt-cache dpkg-deb dpkg-query mktemp grep; do
    command -v "$tool" >/dev/null 2>&1 || fail "missing container tool: $tool"
done
package=$(dpkg-deb -f "$deb" Package) || fail 'cannot read .deb package metadata'
[ "$package" = libfprint-egis0575 ] || fail 'expected package libfprint-egis0575'
expected_version=$(dpkg-deb -f "$deb" Version) || fail 'cannot read .deb version'
[ -n "$expected_version" ] || fail 'the .deb has no Version'
# CI 50127761253 found a LIBGUSB_0.1.0 ABI mismatch in the bookworm/generic artifact.
# Reject the wrong artifact before any APT operation, even if it was renamed.
case "$expected_version" in
    *ubuntu26.04) ;;
    *) fail 'requires a native .deb Version ending in ubuntu26.04, not the generic Debian package' ;;
esac
depends=$(dpkg-deb -f "$deb" Depends) || fail 'cannot read .deb dependencies'
if printf '%s\n' "$depends" | grep -Eq '(^|[,|])[[:space:]]*libgusb2([[:space:](,:]|$)'; then
    fail 'native .deb Depends must not contain libgusb2'
else
    dependency_status=$?
    [ "$dependency_status" -eq 1 ] || fail 'cannot inspect .deb dependencies'
fi
printf '%s\n' "$depends" | grep -Eq '(^|,)[[:space:]]*libgusb2a([[:space:]]*\([^)]*\))?[[:space:]]*(,|$)' ||
    fail 'native .deb Depends must require libgusb2a directly'

workdir=$(mktemp -d /tmp/egis0575-ubuntu-install.XXXXXX) || fail 'cannot create temporary directory'
readonly workdir
cleanup ()
{
    result=$?
    trap - 0
    # workdir is exactly the directory this script created; no other deletion.
    rm -rf -- "$workdir" || {
        printf 'FAIL: cannot remove the script temporary directory\n' >&2
        [ "$result" -ne 0 ] || result=1
    }
    exit "$result"
}
trap cleanup 0
trap 'exit 1' HUP INT TERM

run_logged ()
{
    description=$1
    logfile=$2
    shift 2
    if ! "$@" >"$logfile" 2>&1; then
        printf 'Output for %s:\n' "$description" >&2
        cat "$logfile" >&2 || true
        fail "$description"
    fi
}

installed_version ()
{
    status=$(dpkg-query -W -f='${db:Status-Status}' "$1" 2>/dev/null) || return 1
    [ "$status" = installed ] || return 1
    dpkg-query -W -f='${Version}' "$1"
}

snapshot_pam ()
{
    [ -d /etc/pam.d ] || fail 'missing /etc/pam.d'
    find -L /etc/pam.d -type f -exec sha256sum -- {} + >"$workdir/pam.unsorted" ||
        fail 'cannot hash PAM configuration'
    sort "$workdir/pam.unsorted" >"$1" || fail 'cannot record PAM hashes'
}

printf 'PASS: Ubuntu 26.04 root-container guard and .deb metadata\n'
DEBIAN_FRONTEND=noninteractive
export DEBIAN_FRONTEND

# Do not add repositories. Refuse non-Ubuntu package indexes before installing.
run_logged 'apt-get update failed' "$workdir/apt-update.log" apt-get update
run_logged 'cannot inspect APT origins' "$workdir/apt-policy.log" apt-cache policy
ubuntu_indexes=0
while IFS= read -r line; do
    case "$line" in
        *'release '*)
            release=${line#*release }
            [ "$release" = a=now ] && continue
            case ",$release," in
                *,o=Ubuntu,*) ;;
                *) fail 'APT indexes must come only from native Ubuntu sources' ;;
            esac
            case ",$release," in
                *,v=26.04,*) ;;
                *) fail 'APT indexes must match Ubuntu 26.04' ;;
            esac
            ubuntu_indexes=$((ubuntu_indexes + 1))
            ;;
    esac
done < "$workdir/apt-policy.log"
[ "$ubuntu_indexes" -gt 0 ] || fail 'no native Ubuntu 26.04 indexes found'
if installed_version libgusb2 >/dev/null; then
    fail 'foreign/old libgusb2 must not be installed in the test container'
fi

run_logged 'cannot install the native Ubuntu baseline' "$workdir/apt-baseline.log" \
    apt-get install -y --no-install-recommends \
    fprintd libpam-fprintd python3 libc-bin coreutils findutils diffutils grep
fprintd_before=$(installed_version fprintd) || fail 'baseline fprintd is not installed'
pam_before=$(installed_version libpam-fprintd) || fail 'baseline libpam-fprintd is not installed'
installed_version libfprint-2-2 >/dev/null || fail 'baseline system libfprint-2-2 is not installed'
printf 'fprintd=%s\nlibpam-fprintd=%s\n' "$fprintd_before" "$pam_before" >"$workdir/baseline.versions"
snapshot_pam "$workdir/pam.before"
printf 'PASS: native fprintd/PAM baseline versions and PAM hashes recorded\n'

run_logged 'target .deb dependency simulation failed' "$workdir/apt-simulate.log" \
    apt-get -s install --no-install-recommends "$deb"
while read -r operation planned_package rest; do
    case "$operation" in
        Remv|Purg)
            case "${planned_package%%:*}" in
                fprintd|libpam-fprintd)
                    cat "$workdir/apt-simulate.log" >&2 || true
                    fail 'APT simulation would remove fprintd or libpam-fprintd'
                    ;;
            esac
            ;;
    esac
done < "$workdir/apt-simulate.log"
# Removing libfprint-2-2 is allowed: the target package keeps that Conflicts.
printf 'PASS: APT simulation preserves fprintd and libpam-fprintd\n'
run_logged 'target .deb installation failed' "$workdir/apt-install.log" \
    apt-get install -y --no-install-recommends "$deb"
run_logged 'apt-get check failed' "$workdir/apt-check.log" apt-get check

actual_version=$(installed_version libfprint-egis0575) || fail 'driver package is not installed'
[ "$actual_version" = "$expected_version" ] || fail 'installed driver version differs from the .deb'
fprintd_after=$(installed_version fprintd) || fail 'fprintd was removed'
pam_after=$(installed_version libpam-fprintd) || fail 'libpam-fprintd was removed'
[ "$fprintd_after" = "$fprintd_before" ] || fail 'fprintd version changed'
[ "$pam_after" = "$pam_before" ] || fail 'libpam-fprintd version changed'
if installed_version libfprint-2-2 >/dev/null; then
    fail 'conflicting system libfprint-2-2 is still installed'
fi
if installed_version libgusb2 >/dev/null; then
    fail 'foreign/old libgusb2 was installed'
fi
gusb_version=$(installed_version libgusb2a) || fail 'native libgusb2a is not installed'
run_logged 'cannot inspect native libgusb2a versions' "$workdir/gusb-versions.log" \
    apt-cache madison libgusb2a
if ! python3 -I - "$workdir/gusb-versions.log" "$gusb_version" >"$workdir/gusb-origin.log" 2>&1 <<'PY'
import sys
from pathlib import Path

rows = (line.split("|") for line in Path(sys.argv[1]).read_text().splitlines())
if not any(len(row) >= 3 and row[0].strip().split(":")[0] == "libgusb2a"
           and row[1].strip() == sys.argv[2] and row[2].strip() for row in rows):
    raise SystemExit("installed libgusb2a version is absent from native Ubuntu indexes")
PY
then
    fail 'installed libgusb2a version is not available from native Ubuntu indexes'
fi
snapshot_pam "$workdir/pam.after"
cmp -s "$workdir/pam.before" "$workdir/pam.after" || fail 'PAM configuration hashes changed'
printf 'PASS: driver version, preserved fprintd/PAM, library replacement and native libgusb2a\n'

run_logged 'cannot list installed driver files' "$workdir/driver.files" dpkg-query -L libfprint-egis0575
library=
while IFS= read -r file; do
    case "$file" in
        */libfprint-2.so.2)
            [ -f "$file" ] || continue
            [ -z "$library" ] || fail 'multiple installed libfprint-2.so.2 paths'
            library=$file
            ;;
    esac
done < "$workdir/driver.files"
[ -n "$library" ] || fail 'cannot find the installed libfprint-2.so.2'
run_logged 'cannot list installed fprintd files' "$workdir/fprintd.files" dpkg-query -L fprintd
fprintd_binary=
while IFS= read -r file; do
    case "$file" in
        */fprintd)
            [ -f "$file" ] && [ -x "$file" ] || continue
            [ -z "$fprintd_binary" ] || fail 'multiple executable files named fprintd'
            fprintd_binary=$file
            ;;
    esac
done < "$workdir/fprintd.files"
[ -n "$fprintd_binary" ] || fail 'cannot find the installed executable named fprintd'

for binary in "$library" "$fprintd_binary"; do
    run_logged 'ldd -r failed' "$workdir/ldd.log" ldd -r "$binary"
    if grep -Eq 'not found|undefined symbol:|not a dynamic executable|statically linked' "$workdir/ldd.log"; then
        cat "$workdir/ldd.log" >&2 || true
        fail 'ldd -r reported a missing library or unresolved symbol'
    else
        grep_status=$?
        [ "$grep_status" -eq 1 ] || fail 'cannot inspect ldd -r output'
    fi
done
if ! python3 -I - "$library" >"$workdir/ctypes.log" 2>&1 <<'PY'
import ctypes
import os
import sys

ctypes.CDLL(sys.argv[1], mode=os.RTLD_NOW | os.RTLD_LOCAL)
PY
then
    cat "$workdir/ctypes.log" >&2 || true
    fail 'libfprint RTLD_NOW loading failed'
fi
printf 'PASS: libfprint/fprintd ldd -r and libfprint RTLD_NOW loading\n'
# --help exits before daemon, D-Bus and USB work; do not invoke the bare daemon.
if ! LD_BIND_NOW=1 timeout 15s "$fprintd_binary" --help >"$workdir/fprintd-help.log" 2>&1; then
    cat "$workdir/fprintd-help.log" >&2 || true
    fail 'LD_BIND_NOW=1 fprintd --help failed or timed out'
fi
printf 'PASS: LD_BIND_NOW=1 fprintd --help\n'
printf 'PASS: Ubuntu 26.04 software installation checks (not full ABI, USB or security acceptance)\n'
