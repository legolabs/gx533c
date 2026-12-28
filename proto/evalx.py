# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 Legolabs srl
"""Score experiments: genuine vs mirrored stand-ins (and real other fingers when present)."""
import glob, os, sys
import multiprocessing as mp
import numpy as np
import fpalg, eval0

DATA = eval0.DATA
labels = [l for l in sorted(os.listdir(DATA)) if len(glob.glob(f"{DATA}/{l}/*.npz")) >= 5]
sets = {l: eval0.load(l) for l in labels}
gal = [fpalg.View(i, m) for i, m, info in sets["A_enroll"] if info["cover"] > 0.5]
probes = []          # (kind, img, mask)
for img, mask, info in sets.get("A_verify", []):
    if info["cover"] > 0.5:
        probes.append(("gen", img, mask))
        probes.append(("mir", np.ascontiguousarray(img[:, ::-1]), np.ascontiguousarray(mask[:, ::-1])))
        probes.append(("mir", np.ascontiguousarray(img[::-1, :]), np.ascontiguousarray(mask[::-1, :])))
for l in labels:
    if l[0] != "A":
        for img, mask, info in sets[l]:
            if info["cover"] > 0.5:
                probes.append(("imp", img, mask))

def job(args):
    k, kw = args
    _, img, mask = probes[k]
    return max(fpalg.correlate(img, mask, v, **kw) for v in gal)

def run(kw):
    with mp.get_context("fork").Pool(11) as pool:
        res = pool.map(job, [(k, kw) for k in range(len(probes))])
    out = {}
    for (kind, _, _), r in zip(probes, res):
        out.setdefault(kind, []).append(r)
    return out

if __name__ == "__main__":
    for kw in (dict(power=0.5), dict(power=1.0), dict(min_overlap=0.5)):
        out = run(kw)
        print(kw)
        for kind, rs in out.items():
            sc = np.sort([r[0] for r in rs])
            print(f"  {kind} n={len(sc)} min={sc[0]:.2f} p10={sc[len(sc)//10]:.2f} med={np.median(sc):.2f} max={sc[-1]:.2f}  top:{np.round(sc[-3:],2)} low:{np.round(sc[:3],2)}")
