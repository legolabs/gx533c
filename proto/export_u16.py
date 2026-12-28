# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 Legolabs srl
"""Dump the recorded touches as flat uint16 files for the C test tool.
<label>.u16 has the best-covered frame of each touch, <label>_f<k>.u16 the k-th."""
import glob, os
import numpy as np
import fpalg
DATA = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "data")
OUT = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "data_u16")
os.makedirs(OUT, mode=0o700, exist_ok=True)
for label in sorted(os.listdir(DATA)):
    files = sorted(glob.glob(f"{DATA}/{label}/*.npz"))
    if not files:
        continue
    outs = {k: open(os.open(f"{OUT}/{label}{k}.u16", os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600), "wb") for k in ("", "_f0", "_f1", "_f2")}
    for path in files:
        d = np.load(path)
        covers = [float((fr < fpalg.SAT).mean()) for fr in d["frames"]]
        bg = d["bg_l"].astype("<u2").tobytes()
        outs[""].write(d["frames"][int(np.argmax(covers))].astype("<u2").tobytes() + bg)
        for k in range(3):
            fr = d["frames"][k] if k < len(d["frames"]) else np.full((88, 108), 4095)
            outs[f"_f{k}"].write(fr.astype("<u2").tobytes() + bg)
    for f in outs.values():
        f.close()
    print(label, len(files))
