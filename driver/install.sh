#!/bin/sh
# SPDX-License-Identifier: LGPL-2.1-or-later
# Installs the gx533c module for fprintd and sets Goodix's binary driver for
# the same sensor aside (both would claim it). Undo with uninstall.sh.
# Run as root, e.g.:  sudo ./install.sh
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$HERE/tod/libgx533c-tod.so
MULTIARCH=$(gcc -print-multiarch 2>/dev/null || echo x86_64-linux-gnu)
DIR=/usr/lib/$MULTIARCH/libfprint-2/tod-1
ASIDE=/usr/lib/gx533c-disabled

[ -f "$SRC" ] || { echo "build the driver first (make): $SRC is missing"; exit 1; }
[ -d "$DIR" ] || { echo "$DIR not found: is libfprint-2-tod1 installed?"; exit 1; }
systemctl stop fprintd 2>/dev/null || true
mkdir -p "$ASIDE"
for BLOB in "$DIR"/libfprint-tod-goodix-53xc-*.so; do
  [ -f "$BLOB" ] || continue
  dpkg-divert --local --rename --divert "$ASIDE/$(basename "$BLOB")" --add "$BLOB"
done
install -o root -g root -m 0644 "$SRC" "$DIR/libgx533c-tod.so"
echo "installed. fprintd starts by itself at the next use; enrol your fingers again."
ls -la "$DIR" "$ASIDE"
