# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 Legolabs srl
"""First look: correlation scores, genuine vs the same finger's other touches."""
import glob, os, sys, time
import numpy as np
import fpalg

DATA = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "data")

def load(label):
    out = []
    for f in sorted(glob.glob(f"{DATA}/{label}/*.npz")):
        d = np.load(f)
        best = None
        for fr in d["frames"]:
            img, mask, info = fpalg.clean(fr, d["bg_l"])
            if best is None or info["cover"] > best[2]["cover"]:
                best = (img, mask, info)
        out.append(best)
    return out

if __name__ == "__main__":
    sets = {l: load(l) for l in sorted(os.listdir(DATA)) if len(glob.glob(f"{DATA}/{l}/*.npz")) >= 5}
    for l, s in sets.items():
        print(l, len(s), "cover:", " ".join(f"{x[2]['cover']:.2f}" for x in s))
        print("   contrast:", " ".join(f"{x[2]['contrast']:.0f}" for x in s))
    gal = [fpalg.View(i, m) for i, m, info in sets["A_enroll"] if info["cover"] > 0.5]
    print("gallery views:", len(gal))
    t0 = time.time()
    for l, s in sets.items():
        if l == "A_enroll":
            continue
        scores = []
        for img, mask, info in s:
            if info["cover"] < 0.4:
                scores.append(None); continue
            r = max(fpalg.correlate(img, mask, v) for v in gal)
            scores.append(r)
        print(l, " ".join("----" if r is None else f"{r[0]:.2f}" for r in scores))
        print("   ovl", " ".join("----" if r is None else f"{r[1]:.2f}" for r in scores))
    print("time", round(time.time() - t0, 1))
