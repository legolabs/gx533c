#!/bin/bash
# SPDX-License-Identifier: LGPL-2.1-or-later
# Copies the driver into a libfprint source tree as an in-tree driver
# (libfprint/drivers/gx533c) and registers it in libfprint's build files.
#   packaging/upstream-port.sh /path/to/libfprint
# The same sources serve the stand-alone TOD module; only the module export
# at the end of gx_tod.c is dropped. Afterwards, in the libfprint tree:
#   meson setup _build && ninja -C _build && ninja -C _build libfprint/sync-udev-hwdb
set -euo pipefail
TREE=${1:?usage: upstream-port.sh <libfprint tree>}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
[ -f "$TREE/libfprint/fpi-device.h" ] || { echo "$TREE is not a libfprint tree"; exit 1; }
D=$TREE/libfprint/drivers/gx533c
mkdir -p "$D"
cp "$ROOT"/driver/gx_core.c "$ROOT"/driver/gx_core.h "$ROOT"/driver/gx_alg.c "$ROOT"/driver/gx_alg.h "$D/"

python3 - "$ROOT/driver/gx_tod.c" "$D/gx533c.c" "$TREE" <<'PY'
import re, sys
src, dst, tree = sys.argv[1:]
s = open(src).read()
i = s.index("/* What the loader looks for. */")
s = s[:i].rstrip() + "\n"
s = s.replace("#include <gmodule.h>\n", "")
s = s.replace(''' * Goodix 27c6:533c - libfprint driver module (Ubuntu "touch other drivers"
 * loader: a shared object exporting fpi_tod_shared_driver_get_type).
''', ''' * Goodix 27c6:533c (GF5288 behind a GM168SEC controller) - libfprint driver.
''')
s = s.replace('"Goodix 533c fingerprint sensor (open driver)"', '"Goodix 533C Fingerprint Sensor"')
assert "fpi_tod" not in s and "gmodule" not in s
open(dst, "w").write(s)

def edit(path, fn):
    p = f"{tree}/{path}"; t = open(p).read(); n = fn(t)
    assert n != t or "gx533c" in t or "533c" not in t.lower(), f"nothing changed in {path}"
    open(p, "w").write(n)

def top(t):
    if "'gx533c'" in t: return t
    a = "    'secugen': {},\n"
    assert a in t
    return t.replace(a, a + "    'gx533c': { 'helper': ['openssl'] },\n")
edit("meson.build", top)

def lib(t):
    if "'gx533c'" in t: return t
    a = "    'secugen' : files('drivers/secugen.c'),\n"
    assert a in t
    return t.replace(a, a + """    'gx533c' : files(
        'drivers/gx533c/gx533c.c',
        'drivers/gx533c/gx_core.c',
        'drivers/gx533c/gx_alg.c',
    ),
""")
edit("libfprint/meson.build", lib)

# the sensor leaves the list of known-unsupported devices
edit("libfprint/fprint-list-udev-hwdb.c",
     lambda t: t.replace("  { .vid = 0x27c6, .pid = 0x533c },\n", ""))
PY
echo "ported to $D"
