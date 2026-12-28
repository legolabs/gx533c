# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 Legolabs srl
"""Image clean-up and matching experiments for the GF5288 (108x88) frames.

Prototype in numpy: what works here gets ported to C in the driver.
"""
import numpy as np
from scipy import ndimage as ndi

H, W = 88, 108
SAT = 4090


def clean(frame, bg):
    """Raw finger frame + no-finger reference -> (ridge image, mask, info).

    ridge image: band-passed, locally normalised, ridges and valleys around 0.
    mask: True where the finger is in contact and the pixel is usable.
    """
    F = frame.astype(np.float32)
    B = bg.astype(np.float32)
    contact = F < SAT
    cover = float(contact.mean())
    if contact.sum() < 500:
        return np.zeros((H, W), np.float32), np.zeros((H, W), bool), dict(cover=cover, a=0, contrast=0)
    # Fixed-pattern removal: the no-finger frame, scaled and shifted to fit.
    x, y = B[contact], F[contact]
    a = float(((x - x.mean()) * (y - y.mean())).sum() / max(((x - x.mean()) ** 2).sum(), 1e-6))
    b = float(y.mean() - a * x.mean())
    R = F - (a * B + b)
    # Keep away from the edge of the contact area, where the signal ramps.
    mask = ndi.binary_erosion(contact, iterations=3, border_value=1)
    m = mask.astype(np.float32)

    def blur(img, s):
        return ndi.gaussian_filter(img * m, s, mode="constant") / np.maximum(ndi.gaussian_filter(m, s, mode="constant"), 1e-3)

    band = blur(R, 1.0) - blur(R, 4.5)
    energy = np.sqrt(np.maximum(blur(band * band, 6.0), 1e-6))
    out = np.clip(band / np.maximum(energy, 4.0), -3, 3) * m
    return out.astype(np.float32), mask, dict(cover=float(mask.mean()), a=a, contrast=float(np.median(energy[mask])) if mask.any() else 0.0)


def _rot(img, deg, order=1):
    return ndi.rotate(img, deg, reshape=False, order=order, mode="constant", cval=0.0)


N = 256
_YY, _XX = np.meshgrid(np.fft.fftfreq(N) * N, np.fft.fftfreq(N) * N, indexing="ij")


def _pad_fft(img):
    p = np.zeros((N, N), np.float32)
    p[:H, :W] = img
    return np.fft.rfft2(p)


class View:
    """One cleaned image with what is needed to correlate against it."""

    def __init__(self, img, mask):
        self.img, self.mask = img, mask
        m = mask.astype(np.float32)
        self.f_img = _pad_fft(img)
        self.f_mask = _pad_fft(m)
        self.f_sq = _pad_fft(img * img)


def correlate(probe_img, probe_mask, view, angles=range(-24, 25, 4), min_overlap=0.30, power=0.0):
    """Best masked normalised cross-correlation of a probe against a view.

    Returns (score, overlap_fraction, angle, dy, dx).
    """
    best = (-1.0, 0.0, 0, 0, 0)
    need = min_overlap * H * W
    for ang in angles:
        if ang:
            p = _rot(probe_img, ang)
            pm = _rot(probe_mask.astype(np.float32), ang) > 0.9
            p = p * pm
        else:
            p, pm = probe_img, probe_mask
        pmf = pm.astype(np.float32)
        fp, fpm, fps = _pad_fft(p), _pad_fft(pmf), _pad_fft(p * p)
        # corr[d] = sum_x view[x + d] * probe[x]
        num = np.fft.irfft2(view.f_img * np.conj(fp), s=(N, N))
        ovl = np.fft.irfft2(view.f_mask * np.conj(fpm), s=(N, N))
        e_v = np.fft.irfft2(view.f_sq * np.conj(fpm), s=(N, N))
        e_p = np.fft.irfft2(view.f_mask * np.conj(fps), s=(N, N))
        ncc = num / np.sqrt(np.maximum(e_v * e_p, 1e-3))
        if power:
            ncc = ncc * np.power(np.clip(ovl / (H * W), 0, 1), power)
        ncc[ovl < need] = -1
        i = int(np.argmax(ncc))
        iy, ix = divmod(i, N)
        s = float(ncc[iy, ix])
        if s > best[0]:
            best = (s, float(ovl[iy, ix] / (H * W)), ang, int(_YY[iy, ix]), int(_XX[iy, ix]))
    return best
