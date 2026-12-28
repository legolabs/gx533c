# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 Legolabs srl
"""Run the C matcher over genuine and stand-in/real impostor touches; best of the frames of each touch."""
import os, re, subprocess, sys
D = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "data_u16")
EXE = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "driver/gx_eval")
power, minovl = sys.argv[1], sys.argv[2]
K = 0.08
def run(args):
    env = dict(os.environ, GX_POWER=power, GX_MINOVL=minovl)
    out = subprocess.run([EXE, f"{D}/A_enroll.u16"] + args, capture_output=True, text=True, env=env).stdout
    res = {}
    for name, body in re.findall(r"^(\S+):((?: -?[\d.]+/[\d.]+)*)$", out, re.M):
        res[name] = [tuple(map(float, x.split("/"))) for x in body.split()]
    return res
def margin(p): return p[0] - K / max(p[1], 0.05)
def best(frames): return max(frames, key=margin)
labels = sorted({f.split("_f")[0] for f in os.listdir(D) if "_f0" in f})
groups = {"genuine": [("A_verify", "")]}
groups["mirror"] = [("A_verify", ":h"), ("A_verify", ":v"), ("A_enroll", ":h"), ("A_enroll", ":v")]
groups["other fingers"] = [(l, "") for l in labels if not l.startswith("A")]
for g, sets in groups.items():
    rows = []
    for label, flip in sets:
        args = [f"{D}/{label}_f{k}.u16{flip}" for k in range(3)]
        r = run(args)
        per = list(zip(*[r[a] for a in args]))
        rows += [(best(t[:1]), best(t)) for t in per]
    if not rows: continue
    for title, idx in (("first frame", 0), ("best of 3", 1)):
        ms = sorted(margin(r[idx]) for r in rows)
        print(f"{g:14s} {title:11s} n={len(ms)} margin min {ms[0]:.2f} p10 {ms[len(ms)//10]:.2f} med {ms[len(ms)//2]:.2f} p90 {ms[-1-len(ms)//10]:.2f} max {ms[-1]:.2f}")
    if g != "genuine":
        top = sorted(rows, key=lambda r: -margin(r[1]))[:6]
        print("   top:", " ".join(f"{r[1][0]:.2f}/{r[1][1]:.2f}" for r in top))
    if g == "genuine":
        print("   best-of-3 ncc/ovl:", " ".join(f"{r[1][0]:.2f}/{r[1][1]:.2f}" for r in rows))
        print("   margins          :", " ".join(f"{margin(r[1]):.2f}" for r in rows))
