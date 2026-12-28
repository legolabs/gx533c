# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 Legolabs srl
"""Matching experiments, second round: enrolment views stitched into one map.

A single 5.4 x 4.4 mm view overlaps a new touch only partly, and a small
overlap of roughly parallel ridges is not distinctive. Stitching the enrolment
touches into one larger map lets a new touch be compared over (almost) its
whole area, which is.

Conventions: images are [y, x]; a pose is a 3x3 matrix taking pixel
coordinates (x, y, 1) of one image to another's.
"""
import numpy as np
from scipy import fft as sfft
from scipy import ndimage as ndi

from fpalg import H, W, clean  # noqa: F401  (clean is re-exported)

CANVAS = 256                     # the stitched map, in pixels
CX, CY = (W - 1) / 2.0, (H - 1) / 2.0


def pose(angle_deg, dx, dy, cx=CX, cy=CY):
    """Rotate by angle about (cx, cy), then shift by (dx, dy)."""
    a = np.deg2rad(angle_deg)
    c, s = np.cos(a), np.sin(a)
    return np.array([[c, -s, cx - c * cx + s * cy + dx],
                     [s, c, cy - s * cx - c * cy + dy],
                     [0, 0, 1.0]])


def warp(img, M, shape, order=1):
    """Resample img under pose M (source -> destination) onto a destination of the given shape."""
    Mi = np.linalg.inv(M)
    # ndimage wants destination (y, x) -> source (y, x)
    A = np.array([[Mi[1, 1], Mi[1, 0]], [Mi[0, 1], Mi[0, 0]]])
    off = np.array([Mi[1, 2], Mi[0, 2]])
    return ndi.affine_transform(img, A, offset=off, output_shape=shape, order=order, mode="constant", cval=0.0)


def _fft(img, n):
    return sfft.rfft2(img, s=(n, n), workers=1)


class Target:
    """Something to correlate probes against: a view or a stitched map."""

    def __init__(self, img, mask, n=None):
        self.img = img.astype(np.float32)
        self.mask = mask.astype(bool)
        h, w = img.shape
        self.n = n or int(2 ** np.ceil(np.log2(max(h, w) + max(H, W))))
        m = self.mask.astype(np.float32)
        self.f_img = _fft(self.img * m, self.n)
        self.f_mask = _fft(m, self.n)
        self.f_sq = _fft(self.img * self.img * m, self.n)


def best_pose(img, mask, target, angles=range(-24, 25, 4), min_overlap=0.30, power=0.5, refine=True):
    """Coarse search over the given angles, then 1-degree steps around the best."""
    best = _search(img, mask, target, angles, min_overlap, power)
    if refine and best[3] is not None:
        a0 = best[4]
        fine = _search(img, mask, target, [a0 + d for d in (-3, -2, -1, 1, 2, 3)], min_overlap, power)
        if fine[0] > best[0]:
            best = fine
    return best[:4]


def _search(img, mask, target, angles, min_overlap, power):
    """Search rotation and shift of a probe against a target.

    Score = normalised cross-correlation over the overlap, times
    (overlap / probe area) ** power. Overlap is counted against the probe's
    own usable area. Returns (score, ncc, overlap_fraction, pose_matrix).
    """
    n = target.n
    area = max(float(mask.sum()), 1.0)
    need = min_overlap * area
    best = (-1.0, 0.0, 0.0, None, 0)
    freq = sfft.fftfreq(n) * n
    for ang in angles:
        M = pose(ang, 0, 0)
        if ang:
            pm = warp(mask.astype(np.float32), M, (H, W)) > 0.9
            p = warp(img, M, (H, W)) * pm
        else:
            pm, p = mask, img * mask
        pmf = pm.astype(np.float32)
        fp, fpm, fps = _fft(p, n), _fft(pmf, n), _fft(p * p, n)
        num = sfft.irfft2(target.f_img * np.conj(fp), s=(n, n), workers=1)
        ovl = sfft.irfft2(target.f_mask * np.conj(fpm), s=(n, n), workers=1)
        e_t = sfft.irfft2(target.f_sq * np.conj(fpm), s=(n, n), workers=1)
        e_p = sfft.irfft2(target.f_mask * np.conj(fps), s=(n, n), workers=1)
        ncc = num / np.sqrt(np.maximum(e_t * e_p, 1e-3))
        frac = np.clip(ovl / area, 0, 1)
        score = ncc * np.power(frac, power) if power else ncc.copy()
        score[ovl < need] = -1
        i = int(np.argmax(score))
        iy, ix = divmod(i, n)
        if score[iy, ix] > best[0]:
            best = (float(score[iy, ix]), float(ncc[iy, ix]), float(frac[iy, ix]), pose(ang, freq[ix], freq[iy]), ang)
    return best


def stitch(views, min_edge=0.45, log=None):
    """Register enrolment views to each other and blend them into one map.

    views: list of (img, mask). Returns (map_img, map_mask, poses) where
    poses[i] is view i's pose on the map, or None if it could not be placed.
    """
    n = len(views)
    targets = [Target(i, m) for i, m in views]
    edges = {}
    for a in range(n):
        for b in range(a + 1, n):
            s, ncc, frac, M = best_pose(views[a][0], views[a][1], targets[b])
            if s >= min_edge:
                edges[(a, b)] = (s, M)                       # a -> b
                edges[(b, a)] = (s, np.linalg.inv(M))        # b -> a
    if log:
        log(f"stitch: {len(edges) // 2} usable pairs out of {n * (n - 1) // 2}")
    # Grow a tree from the best-connected view, always adding the strongest edge.
    degree = [sum(1 for (a, b) in edges if a == i) for i in range(n)]
    root = int(np.argmax(degree))
    place = {root: np.eye(3)}
    while True:
        cand = [(s, a, b, M) for (a, b), (s, M) in edges.items() if b in place and a not in place]
        if not cand:
            break
        s, a, b, M = max(cand, key=lambda c: c[0])
        place[a] = place[b] @ M
    # Centre the placed views on the canvas.
    corners = np.array([[0, 0, 1], [W - 1, 0, 1], [0, H - 1, 1], [W - 1, H - 1, 1]]).T
    pts = np.hstack([(P @ corners)[:2] for P in place.values()])
    shift = np.eye(3)
    shift[0, 2] = (CANVAS - 1) / 2 - (pts[0].min() + pts[0].max()) / 2
    shift[1, 2] = (CANVAS - 1) / 2 - (pts[1].min() + pts[1].max()) / 2
    acc = np.zeros((CANVAS, CANVAS), np.float32)
    wsum = np.zeros((CANVAS, CANVAS), np.float32)
    poses = [None] * n
    for i, P in place.items():
        P = shift @ P
        poses[i] = P
        wm = warp(views[i][1].astype(np.float32), P, (CANVAS, CANVAS))
        acc += warp(views[i][0], P, (CANVAS, CANVAS)) * (wm > 0.9)
        wsum += (wm > 0.9)
    mask = wsum > 0
    img = np.where(mask, acc / np.maximum(wsum, 1), 0)
    # Blending slightly misaligned ridges lowers their amplitude: bring the local energy back to 1.
    m = mask.astype(np.float32)
    e = ndi.gaussian_filter(img * img * m, 6) / np.maximum(ndi.gaussian_filter(m, 6), 1e-3)
    img = np.clip(img / np.sqrt(np.maximum(e, 0.05)), -3, 3) * m
    return img.astype(np.float32), mask, poses


def stitch_incremental(views, min_score=0.5, log=None):
    """Grow the map one view at a time, each registered against the map so far.

    Registering against everything already placed gives each new view far more
    overlap than any single pairwise comparison, so placements are reliable.
    Pixels already on the map are kept (no averaging: averaging ridges that
    are a pixel apart washes them out).
    """
    n = len(views)
    # Start from the largest, cleanest view, placed mid-canvas.
    root = int(np.argmax([m.sum() for _, m in views]))
    P0 = np.eye(3)
    P0[0, 2], P0[1, 2] = (CANVAS - W) / 2, (CANVAS - H) / 2
    img = warp(views[root][0], P0, (CANVAS, CANVAS))
    mask = warp(views[root][1].astype(np.float32), P0, (CANVAS, CANVAS)) > 0.9
    img *= mask
    poses = [None] * n
    poses[root] = P0
    left = set(range(n)) - {root}
    while left:
        target = Target(img, mask, n=512)
        cand = []
        for i in left:
            s, ncc, frac, M = best_pose(views[i][0], views[i][1], target, min_overlap=0.3, power=0.5)
            cand.append((s, ncc, frac, i, M))
        s, ncc, frac, i, M = max(cand, key=lambda c: c[0])
        if s < min_score:
            if log:
                log(f"stitch: {len(left)} views left out (best {s:.2f})")
            break
        wm = warp(views[i][1].astype(np.float32), M, (CANVAS, CANVAS)) > 0.9
        new = wm & ~mask
        img = np.where(new, warp(views[i][0], M, (CANVAS, CANVAS)), img)
        mask |= new
        poses[i] = M
        left.discard(i)
        if log:
            log(f"stitch: +view {i} score {s:.2f} ncc {ncc:.2f} overlap {frac:.2f}, added {new.sum()} px")
    return img.astype(np.float32), mask, poses
