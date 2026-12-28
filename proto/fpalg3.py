# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 Legolabs srl
"""Matcher, third round: the shape that goes into the C driver.

  coarse  half-resolution probe against the half-resolution map, every 4
          degrees, all shifts at once by FFT; keeps the few best placements
  fine    exact masked correlation at full resolution around each of them,
          by sampling the map under the probe (small steps in angle and shift)

A pose here is (angle_deg, tx, ty): map = R(angle) * (probe - c) + c + t,
with c the probe centre, in full-resolution pixels.
"""
import numpy as np
from scipy import fft as sfft
from scipy import ndimage as ndi

from fpalg import H, W, clean  # noqa: F401

MAP = 256
HM = MAP // 2                    # half-resolution map side
HH, HW = H // 2, W // 2          # half-resolution probe
NF = 256                         # FFT side for the coarse search
CX, CY = (W - 1) / 2.0, (H - 1) / 2.0
COARSE_ANGLES = list(range(-48, 49, 4))
KEEP = 6


def half(img, mask):
    """2x2 box reduction of a masked image. Returns (img_half, mask_half)."""
    h, w = img.shape[0] // 2 * 2, img.shape[1] // 2 * 2
    m = mask[:h, :w].astype(np.float32)
    v = (img[:h, :w] * m).reshape(h // 2, 2, w // 2, 2).sum(axis=(1, 3))
    c = m.reshape(h // 2, 2, w // 2, 2).sum(axis=(1, 3))
    return (v / np.maximum(c, 1)) * (c >= 3), c >= 3


def sample(img, x, y):
    """Bilinear sample of img at float coords; outside counts as 0."""
    return ndi.map_coordinates(img, [y, x], order=1, mode="constant", cval=0.0)


class Target:
    """A stitched map, prepared for searching."""

    def __init__(self, img, mask):
        self.img = (img * mask).astype(np.float32)
        self.mask = mask.astype(np.float32)
        hi, hm = half(self.img, mask)
        self.h_rms = float(np.sqrt((hi[hm] ** 2).mean())) if hm.any() else 1.0
        self.f_img = sfft.rfft2(hi.astype(np.float32), s=(NF, NF))
        self.f_mask = sfft.rfft2(hm.astype(np.float32), s=(NF, NF))


def _probe_grid():
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float32)
    return xx - CX, yy - CY


_PX, _PY = _probe_grid()
_HY, _HX = np.mgrid[0:HH, 0:HW].astype(np.float32)
_HCX, _HCY = (HW - 1) / 2.0, (HH - 1) / 2.0
_FREQ = sfft.fftfreq(NF) * NF


def coarse(img, mask, target, min_overlap, power):
    """Best placements at half resolution: list of (score, angle, tx, ty) in full-res pixels."""
    hi, hm = half(img, mask)
    area = max(float(hm.sum()), 1.0)
    rms = float(np.sqrt((hi[hm] ** 2).mean())) if hm.any() else 1.0
    cands = []
    for ang in COARSE_ANGLES:
        a = np.deg2rad(ang)
        c, s = np.cos(a), np.sin(a)
        # rotated[o] = probe[R^-1 (o - c) + c]
        ox, oy = _HX - _HCX, _HY - _HCY
        sx, sy = c * ox + s * oy + _HCX, -s * ox + c * oy + _HCY
        rm = sample(hm.astype(np.float32), sx, sy) > 0.9
        rp = sample(hi, sx, sy) * rm
        fp = sfft.rfft2(rp.astype(np.float32), s=(NF, NF))
        fm = sfft.rfft2(rm.astype(np.float32), s=(NF, NF))
        num = sfft.irfft2(target.f_img * np.conj(fp), s=(NF, NF))
        ovl = sfft.irfft2(target.f_mask * np.conj(fm), s=(NF, NF))
        frac = np.clip(ovl / area, 0, 1)
        score = num / (np.maximum(ovl, 1.0) * target.h_rms * rms) * np.power(frac, power)
        score[ovl < min_overlap * area] = -1
        # a few local peaks per angle
        flat = score.ravel()
        for i in np.argpartition(flat, -3)[-3:]:
            iy, ix = divmod(int(i), NF)
            # half-res shift d: map_h = rot_h + d  ->  full-res translation
            tx = 2 * _FREQ[ix]
            ty = 2 * _FREQ[iy]
            cands.append((float(flat[i]), ang, tx, ty))
    cands.sort(reverse=True)
    out = []
    for c in cands:                      # drop near-duplicates
        if all(abs(c[1] - o[1]) > 4 or abs(c[2] - o[2]) > 6 or abs(c[3] - o[3]) > 6 for o in out):
            out.append(c)
        if len(out) >= KEEP:
            break
    return out


def exact(img, mask, target, ang, tx, ty):
    """Masked NCC of the probe placed on the map. Returns (ncc, overlap_px)."""
    a = np.deg2rad(ang)
    c, s = np.cos(a), np.sin(a)
    mx = c * _PX - s * _PY + CX + tx
    my = s * _PX + c * _PY + CY + ty
    tm = sample(target.mask, mx, my)
    ok = (tm > 0.9) & mask
    n = int(ok.sum())
    if n < 200:
        return 0.0, n
    tv = sample(target.img, mx, my)[ok]
    pv = img[ok]
    return float((tv * pv).sum() / np.sqrt(max((tv * tv).sum() * (pv * pv).sum(), 1e-6))), n


def fine(img, mask, target, ang, tx, ty, min_overlap, power):
    """Hill-climb angle and shift from a coarse placement."""
    area = max(float(mask.sum()), 1.0)

    def score_at(a, x, y):
        ncc, n = exact(img, mask, target, a, x, y)
        frac = min(1.0, n / area)
        if frac < min_overlap:
            return -1.0, ncc, frac
        return ncc * frac ** power, ncc, frac

    best = score_at(ang, tx, ty) + (ang, tx, ty)
    for step_a, step_t in ((2.0, 2.0), (1.0, 1.0), (0.5, 0.5)):
        improved = True
        while improved:
            improved = False
            _, _, _, a0, x0, y0 = best
            for da, dx, dy in ((step_a, 0, 0), (-step_a, 0, 0), (0, step_t, 0), (0, -step_t, 0), (0, 0, step_t), (0, 0, -step_t)):
                r = score_at(a0 + da, x0 + dx, y0 + dy) + (a0 + da, x0 + dx, y0 + dy)
                if r[0] > best[0] + 1e-4:
                    best, improved = r, True
    return best          # (score, ncc, frac, ang, tx, ty)


def match(img, mask, target, min_overlap=0.3, power=1.0):
    """Best placement of a probe on a map: (score, ncc, overlap_fraction, ang, tx, ty)."""
    best = (-1.0, 0.0, 0.0, 0.0, 0.0, 0.0)
    if mask.sum() < 1500:
        return best
    for _, ang, tx, ty in coarse(img, mask, target, min_overlap * 0.8, power):
        r = fine(img, mask, target, ang, tx, ty, min_overlap, power)
        if r[0] > best[0]:
            best = r
    return best


def new_map():
    return np.zeros((MAP, MAP), np.float32), np.zeros((MAP, MAP), bool)


def add_to_map(mimg, mmask, img, mask, ang, tx, ty):
    """Paint the probe's pixels onto the map wherever the map is still empty. Returns pixels added."""
    a = np.deg2rad(ang)
    c, s = np.cos(a), np.sin(a)
    yy, xx = np.mgrid[0:MAP, 0:MAP].astype(np.float32)
    # map -> probe: p = R^-1 (m - c - t) + c
    ux, uy = xx - CX - tx, yy - CY - ty
    px, py = c * ux + s * uy + CX, -s * ux + c * uy + CY
    pm = sample(mask.astype(np.float32), px, py) > 0.9
    new = pm & ~mmask
    mimg[new] = sample(img * mask, px, py)[new]
    mmask |= new
    return int(new.sum())


def enroll(views, accept=0.5, log=None):
    """Build a map from touches in the order given, as the driver will.

    The first good touch seeds the map at its centre. Each later touch is
    placed against the map so far; one that does not fit yet is retried after
    the map has grown.
    """
    mimg, mmask = new_map()
    order = list(range(len(views)))
    first = order.pop(0)
    add_to_map(mimg, mmask, views[first][0], views[first][1], 0.0, (MAP - W) / 2, (MAP - H) / 2)
    pending, placed = order, 1
    progress = True
    while pending and progress:
        progress = False
        for i in list(pending):
            t = Target(mimg, mmask)
            r = match(views[i][0], views[i][1], t, min_overlap=0.3, power=0.5)
            if r[0] >= accept:
                added = add_to_map(mimg, mmask, views[i][0], views[i][1], r[3], r[4], r[5])
                pending.remove(i)
                placed += 1
                progress = True
                if log:
                    log(f"enroll: view {i} score {r[0]:.2f} ncc {r[1]:.2f} ovl {r[2]:.2f} +{added} px")
    if log:
        log(f"enroll: placed {placed}/{len(views)}, area {mmask.sum() / (H * W):.1f} frames")
    return mimg, mmask, placed
