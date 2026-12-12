#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
#
# stage-dkms.sh <version> <destdir> -- stage the DKMS source tree and its host files under <destdir>, as every
# distribution package of the driver installs them (deb, rpm and pacman build from this one script):
#
#   /usr/src/tenstorrent-<version>/       the module source, dkms.conf (PACKAGE_VERSION=<version>)
#   /usr/lib/udev/rules.d/50-tenstorrent.rules
#   /usr/lib/modprobe.d/tenstorrent.conf  the module options, all commented out
#
# The package installs the udev rule itself, so dkms.conf's POST_INSTALL (which copies it into /etc) is dropped.
# The build identity tools/gen-build-id embeds is the package version: the source has no .git once installed, so
# gen-build-id reads the gaema-build-id stamp written here.

set -euo pipefail

[[ $# -eq 2 && -n $1 && -n $2 ]] || { echo "usage: stage-dkms.sh <version> <destdir>" >&2; exit 2; }
ver=$1
dest=$2
src=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
d=$dest/usr/src/tenstorrent-$ver

install -d "$d/tools"
install -m 0644 "$src"/*.c "$src"/*.h "$src/Makefile" "$src/LICENSE" "$d/"
install -m 0755 "$src/tools/gen-build-id" "$src/tools/current-version" "$d/tools/"
printf 'tt-kmd %s\n' "$ver" >"$d/gaema-build-id"
sed -e "s/^PACKAGE_VERSION=.*/PACKAGE_VERSION=\"$ver\"/" -e '/^POST_INSTALL=/d' "$src/dkms.conf" >"$d/dkms.conf"
grep -qx "PACKAGE_VERSION=\"$ver\"" "$d/dkms.conf" || { echo "stage-dkms.sh: dkms.conf has no PACKAGE_VERSION" >&2; exit 1; }

install -D -m 0644 "$src/udev-50-tenstorrent.rules" "$dest/usr/lib/udev/rules.d/50-tenstorrent.rules"
install -D -m 0644 "$src/modprobe.d-tenstorrent.conf" "$dest/usr/lib/modprobe.d/tenstorrent.conf"
