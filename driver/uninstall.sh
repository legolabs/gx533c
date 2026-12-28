#!/bin/sh
# SPDX-License-Identifier: LGPL-2.1-or-later
# Removes the gx533c module and puts Goodix's binary driver back.
# Prints enrolled with either driver stay in /var/lib/fprint.
# Run as root, e.g.:  sudo ./uninstall.sh
set -eu
MULTIARCH=$(gcc -print-multiarch 2>/dev/null || echo x86_64-linux-gnu)
DIR=/usr/lib/$MULTIARCH/libfprint-2/tod-1
ASIDE=/usr/lib/gx533c-disabled

systemctl stop fprintd 2>/dev/null || true
rm -f "$DIR/libgx533c-tod.so"
for KEPT in "$ASIDE"/libfprint-tod-goodix-53xc-*.so; do
  [ -f "$KEPT" ] || continue
  dpkg-divert --local --rename --remove "$DIR/$(basename "$KEPT")"
done
echo "removed. fprintd starts by itself at the next use."
ls -la "$DIR"
