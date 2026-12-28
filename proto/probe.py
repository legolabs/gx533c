# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 Legolabs srl
"""Read-only look at the sensor: firmware, PSK state, OTP. Writes nothing."""
import hashlib
import sys

import gx533c

ZERO_PSK_HASH = hashlib.sha256(bytes(32)).hexdigest()


def main():
    s = gx533c.Sensor(verbose="-v" in sys.argv)
    try:
        s.nop()
        print("firmware :", s.firmware_version())
        h = s.psk_read(0xBB020001, 32)
        if h is None:
            print("psk hash : (no record)")
        else:
            print("psk hash :", h.hex())
            print("           ->", "ALL-ZERO key" if h.hex() == ZERO_PSK_HASH else "NOT the all-zero key")
        sealed = s.psk_read(0xBB010002, 102)
        print("sealed   :", "(no record)" if sealed is None else f"{len(sealed)} bytes")
        otp = s.read_otp()
        print("otp      :", otp.hex(), f"({len(otp)} bytes)")
    finally:
        s.close()


if __name__ == "__main__":
    main()
