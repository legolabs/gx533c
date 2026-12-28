#!/bin/sh
# SPDX-License-Identifier: LGPL-2.1-or-later
# Runs the test server on the old Goodix driver, as root and with the driver's
# real state directory, exactly as it ran inside fprintd. Used only for the
# side-by-side comparison (tools/confronto_gui.py):  pkexec .../blob_helper.sh USER
# If the driver takes the server down, the server is started again and the
# controlling program is told ("@ DIED code").
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
U="${1:-}"
case "$U" in ""|*[!a-z0-9_-]*) echo "@ BAD user"; exit 2 ;; esac
BLOB=/usr/lib/gx533c-disabled
if [ ! -d /var/lib/fprint/goodix ]; then
  echo "@ NOCACHE"   # without its key cache the old driver may re-key the sensor: do not start it
  exit 3
fi
mkdir -p -m 700 /run/gx533c-confronto
echo "@ STORE $(find "/var/lib/fprint/$U" -type f 2>/dev/null | tr '\n' ' ')"
if [ -f /run/gx533c-confronto/g.print ]; then echo "@ OLDPRINT yes"; else echo "@ OLDPRINT no"; fi
export FP_TOD_DRIVERS_DIR=$BLOB STATE_DIRECTORY=/var/lib/fprint FP_TEST_DRIVER=goodix-tod
n=0
while :; do
  "$HERE/fp_test" serve 2>>/run/gx533c-confronto/blob.log
  rc=$?
  [ "$rc" -eq 0 ] && exit 0
  n=$((n + 1))
  echo "@ DIED $rc"
  [ "$n" -ge 8 ] && exit 4
  sleep 1
done
