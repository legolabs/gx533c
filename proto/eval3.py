# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 Legolabs srl
"""Enrol from A_enroll as the driver will, score everything else against the map."""
import glob, os, sys, time
import multiprocessing as mp
import numpy as np
from PIL import Image
import fpalg3, eval0

DATA = eval0.DATA
OUT = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "state")
labels = [l for l in sorted(os.listdir(DATA)) if len(glob.glob(f"{DATA}/{l}/*.npz")) >= 5]
sets = {l: eval0.load(l) for l in labels}
enroll = [(i, m) for i, m, info in sets["A_enroll"] if info["cover"] > 0.6]
t0 = time.time()
mimg, mmask, placed = fpalg3.enroll(enroll, log=print if "-v" in sys.argv else None)
print(f"enrolled {placed}/{len(enroll)} views in {time.time()-t0:.1f}s, map area {mmask.sum()/(88*108):.1f} frames")
Image.fromarray(np.where(mmask, np.clip((mimg + 3) / 6 * 255, 0, 255), 255).astype(np.uint8)).resize((512, 512), Image.NEAREST).save(f"{OUT}/map3.png")
target = fpalg3.Target(mimg, mmask)

probes = []
for img, mask, info in sets.get("A_verify", []):
    probes.append(("gen", img, mask))
    probes.append(("mir", np.ascontiguousarray(img[:, ::-1]), np.ascontiguousarray(mask[:, ::-1])))
    probes.append(("mir", np.ascontiguousarray(img[::-1, :]), np.ascontiguousarray(mask[::-1, :])))
for l in labels:
    if l[0] != "A":
        for img, mask, info in sets[l]:
            probes.append(("imp", img, mask))
            probes.append(("impmir", np.ascontiguousarray(img[:, ::-1]), np.ascontiguousarray(mask[:, ::-1])))

def job(k):
    kind, img, mask = probes[k]
    t = time.time()
    r = fpalg3.match(img, mask, target)
    return r, time.time() - t

if __name__ == "__main__":
    with mp.get_context("fork").Pool(11) as pool:
        res = pool.map(job, range(len(probes)))
    out = {}
    for (kind, _, _), (r, dt) in zip(probes, res):
        out.setdefault(kind, []).append(r)
    print("mean match time %.2fs" % np.mean([dt for _, dt in res]))
    for kind, rs in out.items():
        sc = np.sort([r[0] for r in rs])
        print(f"{kind}: n={len(rs)} score min={sc[0]:.2f} med={np.median(sc):.2f} max={sc[-1]:.2f}")
        print("   score:", " ".join(f"{r[0]:.2f}" for r in rs))
        if kind == "gen":
            print("   ncc  :", " ".join(f"{r[1]:.2f}" for r in rs))
            print("   ovl  :", " ".join(f"{r[2]:.2f}" for r in rs))
