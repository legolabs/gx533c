# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 Legolabs srl
"""Stitch the enrolment touches, then score new touches against the map."""
import glob, os, sys, time
import multiprocessing as mp
import numpy as np
from PIL import Image
import fpalg2, eval0

DATA = eval0.DATA
OUT = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "state")

def stretch(x):
    return np.clip((x + 3) / 6 * 255, 0, 255).astype(np.uint8)

labels = [l for l in sorted(os.listdir(DATA)) if len(glob.glob(f"{DATA}/{l}/*.npz")) >= 5]
sets = {l: eval0.load(l) for l in labels}
enroll = [(i, m) for i, m, info in sets["A_enroll"] if info["cover"] > 0.6]
t0 = time.time()
cache = f"{OUT}/map_A.npz"
if os.path.exists(cache) and "--restitch" not in sys.argv:
    z = np.load(cache); mimg, mmask, poses = z["img"], z["mask"], [None]
else:
    mimg, mmask, poses = fpalg2.stitch_incremental(enroll, log=print)
    np.savez(cache, img=mimg, mask=mmask)
print(f"stitched {sum(p is not None for p in poses)}/{len(enroll)} views in {time.time()-t0:.1f}s, map area = {mmask.sum()/(88*108):.1f} frames")
Image.fromarray(np.where(mmask, stretch(mimg), 255).astype(np.uint8)).resize((512, 512), Image.NEAREST).save(f"{OUT}/mosaic.png")
target = fpalg2.Target(mimg, mmask)

probes = []
for img, mask, info in sets.get("A_verify", []):
    probes.append(("gen", img, mask, info["cover"]))
    if info["cover"] > 0.5:
        probes.append(("mir", np.ascontiguousarray(img[:, ::-1]), np.ascontiguousarray(mask[:, ::-1]), info["cover"]))
        probes.append(("mir", np.ascontiguousarray(img[::-1, :]), np.ascontiguousarray(mask[::-1, :]), info["cover"]))
for l in labels:
    if l[0] != "A":
        for img, mask, info in sets[l]:
            probes.append(("imp:" + l, img, mask, info["cover"]))

def job(k):
    kind, img, mask, cover = probes[k]
    if mask.sum() < 1500:
        return None
    return fpalg2.best_pose(img, mask, target, angles=range(-48, 49, 4), min_overlap=0.5, power=1.0)[:3]

if __name__ == "__main__":
    t0 = time.time()
    with mp.get_context("fork").Pool(11) as pool:
        res = pool.map(job, range(len(probes)))
    print(f"{len(probes)} probes in {time.time()-t0:.1f}s")
    out = {}
    for (kind, _, _, cover), r in zip(probes, res):
        out.setdefault(kind.split(":")[0], []).append((r, cover, kind))
    for kind, rs in out.items():
        ok = [r for r, c, k in rs if r is not None]
        sc = np.sort([r[0] for r in ok])
        print(f"{kind}: n={len(ok)} (+{len(rs)-len(ok)} too partial)  score min={sc[0]:.2f} med={np.median(sc):.2f} max={sc[-1]:.2f}")
        print("   scores:", " ".join(f"{r[0]:.2f}" for r in ok))
        if kind == "gen":
            print("   ncc   :", " ".join(f"{r[1]:.2f}" for r in ok))
            print("   ovl   :", " ".join(f"{r[2]:.2f}" for r in ok))
