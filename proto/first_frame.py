# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 Legolabs srl
"""Open the sensor, establish the channel and grab one frame with no finger."""
import sys
import time

import numpy as np

import gx533c

s = gx533c.Session(verbose="-v" in sys.argv)
try:
    t0 = time.monotonic()
    s.open()
    print(f"open ok in {time.monotonic() - t0:.2f}s  fw={s.firmware} chip={s.chip_id.hex()}")
    print("calibration:", s.calib)
    print("tls:", s.chan.tls.cipher())
    r = s.fdt_manual()
    print("fdt manual:", r.hex())
    for dac_name in ("dac_l", "dac_h"):
        t0 = time.monotonic()
        px = np.array(s.get_image(False, getattr(s.calib, dac_name)), dtype=np.uint16).reshape(gx533c.HEIGHT, gx533c.WIDTH)
        print(f"frame {dac_name}: {time.monotonic() - t0:.3f}s min={px.min()} max={px.max()} mean={px.mean():.1f} std={px.std():.1f} sat={(px >= 4095).mean():.1%}")
finally:
    s.close()
