/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Copyright (C) 2026 Legolabs srl */
/*
 * Goodix 27c6:533c - image clean-up and fingerprint matching. See gx_alg.h.
 *
 * Matching a touch against a map:
 *   coarse  half-resolution touch against the half-resolution map, every 4
 *           degrees, all shifts at once by FFT; the few best placements stay
 *   fine    exact masked correlation at full resolution around each of them,
 *           sampling the map under the touch, in small steps of angle and shift
 * A placement is: map = R(angle) * (touch - centre) + centre + (tx, ty).
 */
#include "gx_alg.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define W GX_W
#define H GX_H
#define SAT 4090
#define HW (W / 2)
#define HH (H / 2)
#define HM (GX_MAP / 2)
#define NF 256              /* FFT side for the coarse search */
#define NF_LOG 8
#define KEEP 6
#define CXF ((W - 1) / 2.0f)
#define CYF ((H - 1) / 2.0f)
#define PI_F 3.14159265358979f

/* ------------------------------------------------------------ clean-up */

/* Masked Gaussian blur: blur(img*m) / blur(m), zeros outside the image. */
static void
blur_masked (const float *img, const float *m, float sigma, float *out)
{
  int r = (int) (4.0f * sigma + 0.5f);
  float k[64] = { 0 }, ksum = 0;
  static float tv[GX_PIXELS], tm[GX_PIXELS];

  if (r > 31)
    r = 31;

  for (int i = -r; i <= r; i++)
    ksum += k[i + r] = expf (-0.5f * (float) (i * i) / (sigma * sigma));
  for (int i = 0; i <= 2 * r; i++)
    k[i] /= ksum;
  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++)
      {
        float sv = 0, sm = 0;
        int lo = x - r < 0 ? 0 : x - r, hi = x + r >= W ? W - 1 : x + r;

        for (int u = lo; u <= hi; u++)
          {
            float kk = k[u - x + r], mm = m[y * W + u];

            sv += kk * img[y * W + u] * mm;
            sm += kk * mm;
          }
        tv[y * W + x] = sv;
        tm[y * W + x] = sm;
      }
  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++)
      {
        float sv = 0, sm = 0;
        int lo = y - r < 0 ? 0 : y - r, hi = y + r >= H ? H - 1 : y + r;

        for (int u = lo; u <= hi; u++)
          {
            float kk = k[u - y + r];

            sv += kk * tv[u * W + x];
            sm += kk * tm[u * W + x];
          }
        out[y * W + x] = sv / (sm > 1e-3f ? sm : 1e-3f);
      }
}

static int
cmp_float (const void *a, const void *b)
{
  float x = *(const float *) a, y = *(const float *) b;

  return (x > y) - (x < y);
}

void
gx_clean (const uint16_t *frame, const uint16_t *reference, GxView *out)
{
  static float R[GX_PIXELS], m[GX_PIXELS], b1[GX_PIXELS], b2[GX_PIXELS], sq[GX_PIXELS], en[GX_PIXELS];
  static uint8_t contact[GX_PIXELS], er[GX_PIXELS];
  double sx = 0, sy = 0, sxx = 0, sxy = 0;
  int n = 0;
  float a, b;

  memset (out, 0, sizeof *out);
  for (int i = 0; i < GX_PIXELS; i++)
    {
      contact[i] = frame[i] < SAT;
      if (contact[i])
        {
          n++;
          sx += reference[i];
          sy += frame[i];
        }
    }
  if (n < 500)
    return;
  /* Fixed-pattern removal: the no-finger frame, scaled and shifted to fit. */
  sx /= n;
  sy /= n;
  for (int i = 0; i < GX_PIXELS; i++)
    if (contact[i])
      {
        double dx = reference[i] - sx;

        sxx += dx * dx;
        sxy += dx * (frame[i] - sy);
      }
  a = (float) (sxy / (sxx > 1e-6 ? sxx : 1e-6));
  b = (float) (sy - a * sx);
  for (int i = 0; i < GX_PIXELS; i++)
    R[i] = frame[i] - (a * reference[i] + b);
  /* Stay 3 pixels away from the edge of the contact area, where the signal
   * ramps. The frame border does not count as an edge. */
  for (int it = 0; it < 3; it++)
    {
      for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
          {
            int i = y * W + x;

            er[i] = contact[i] &&
                    (y == 0 || contact[i - W]) && (y == H - 1 || contact[i + W]) &&
                    (x == 0 || contact[i - 1]) && (x == W - 1 || contact[i + 1]);
          }
      memcpy (contact, er, sizeof er);
    }
  n = 0;
  for (int i = 0; i < GX_PIXELS; i++)
    {
      m[i] = contact[i];
      n += contact[i];
    }
  /* Ridges live between these two scales; then even out the amplitude. */
  blur_masked (R, m, 1.0f, b1);
  blur_masked (R, m, 4.5f, b2);
  for (int i = 0; i < GX_PIXELS; i++)
    {
      b1[i] -= b2[i];
      sq[i] = b1[i] * b1[i];
    }
  blur_masked (sq, m, 6.0f, en);
  for (int i = 0; i < GX_PIXELS; i++)
    {
      float e = sqrtf (en[i] > 1e-6f ? en[i] : 1e-6f);
      float v = b1[i] / (e > 4.0f ? e : 4.0f);

      en[i] = e;
      out->img[i] = contact[i] ? (v > 3 ? 3 : v < -3 ? -3 : v) : 0;
      out->mask[i] = contact[i];
    }
  out->area = n;
  out->cover = (float) n / GX_PIXELS;
  if (n)
    {
      int k = 0;

      for (int i = 0; i < GX_PIXELS; i++)
        if (contact[i])
          sq[k++] = en[i];
      qsort (sq, (size_t) k, sizeof (float), cmp_float);
      out->contrast = sq[k / 2];
    }
}

/* ------------------------------------------------------------------ FFT */

typedef struct
{
  float re, im;
} Cx;

static float fft_cos[NF / 2], fft_sin[NF / 2];
static int fft_rev[NF];
static int fft_ready;

static void
fft_init (void)
{
  if (fft_ready)
    return;
  for (int i = 0; i < NF / 2; i++)
    {
      fft_cos[i] = cosf (2 * PI_F * i / NF);
      fft_sin[i] = sinf (2 * PI_F * i / NF);
    }
  for (int i = 0; i < NF; i++)
    {
      int r = 0;

      for (int b = 0; b < NF_LOG; b++)
        if (i & (1 << b))
          r |= 1 << (NF_LOG - 1 - b);
      fft_rev[i] = r;
    }
  fft_ready = 1;
}

/* In-place 1D FFT of NF points; sign -1 forward, +1 inverse (unscaled). */
static void
fft1 (Cx *a, int sign)
{
  for (int i = 0; i < NF; i++)
    {
      int j = fft_rev[i];

      if (j > i)
        {
          Cx t = a[i];

          a[i] = a[j];
          a[j] = t;
        }
    }
  for (int len = 2; len <= NF; len <<= 1)
    {
      int half = len >> 1, step = NF / len;

      for (int i = 0; i < NF; i += len)
        for (int k = 0; k < half; k++)
          {
            float wr = fft_cos[k * step], wi = sign * fft_sin[k * step];
            Cx *u = &a[i + k], *v = &a[i + k + half];
            float tr = v->re * wr - v->im * wi, ti = v->re * wi + v->im * wr;

            v->re = u->re - tr;
            v->im = u->im - ti;
            u->re += tr;
            u->im += ti;
          }
    }
}

/* rows: how many leading rows are not all zero (the rest is skipped on the
 * first pass, which is where a small image in a big field saves time). */
static void
fft2 (Cx *a, int sign, int rows)
{
  Cx col[NF];

  for (int y = 0; y < rows; y++)
    fft1 (a + y * NF, sign);
  for (int x = 0; x < NF; x++)
    {
      for (int y = 0; y < NF; y++)
        col[y] = a[y * NF + x];
      fft1 (col, sign);
      for (int y = 0; y < NF; y++)
        a[y * NF + x] = col[y];
    }
}

/* --------------------------------------------------------------- targets */

struct _GxTarget
{
  const GxMap *map;
  float        h_rms;
  Cx          *f_img;   /* spectrum of the half-resolution map */
  Cx          *f_mask;  /* spectrum of its mask */
};

/* 2x2 box reduction of a masked image. */
static void
half_res (const float *img, const uint8_t *mask, int w, int h, float *oimg, uint8_t *omask)
{
  for (int y = 0; y < h / 2; y++)
    for (int x = 0; x < w / 2; x++)
      {
        float v = 0;
        int c = 0;

        for (int dy = 0; dy < 2; dy++)
          for (int dx = 0; dx < 2; dx++)
            {
              int i = (2 * y + dy) * w + 2 * x + dx;

              if (mask[i])
                {
                  v += img[i];
                  c++;
                }
            }
        omask[y * (w / 2) + x] = c >= 3;
        oimg[y * (w / 2) + x] = c >= 3 ? v / c : 0;
      }
}

GxTarget *
gx_target_new (const GxMap *map)
{
  GxTarget *t = calloc (1, sizeof *t);
  float *hi = malloc (sizeof (float) * HM * HM);
  uint8_t *hm = malloc (HM * HM);
  double e = 0;
  int n = 0;

  fft_init ();
  t->map = map;
  t->f_img = calloc (NF * NF, sizeof (Cx));
  t->f_mask = calloc (NF * NF, sizeof (Cx));
  half_res (map->img, map->mask, GX_MAP, GX_MAP, hi, hm);
  for (int y = 0; y < HM; y++)
    for (int x = 0; x < HM; x++)
      {
        int i = y * HM + x;

        t->f_img[y * NF + x].re = hi[i];
        t->f_mask[y * NF + x].re = hm[i];
        if (hm[i])
          {
            e += hi[i] * hi[i];
            n++;
          }
      }
  t->h_rms = n ? (float) sqrt (e / n) : 1.0f;
  if (t->h_rms < 1e-3f)
    t->h_rms = 1.0f;
  fft2 (t->f_img, -1, HM);
  fft2 (t->f_mask, -1, HM);
  free (hi);
  free (hm);
  return t;
}

void
gx_target_free (GxTarget *t)
{
  if (!t)
    return;
  free (t->f_img);
  free (t->f_mask);
  free (t);
}

/* ---------------------------------------------------------------- search */

static inline float
bilinear (const float *img, int w, int h, float x, float y)
{
  int x0 = (int) floorf (x), y0 = (int) floorf (y);
  float fx = x - x0, fy = y - y0, v = 0;

  if (x0 < -1 || y0 < -1 || x0 >= w || y0 >= h)
    return 0;
  if (x0 >= 0 && y0 >= 0)
    v += img[y0 * w + x0] * (1 - fx) * (1 - fy);
  if (x0 + 1 < w && y0 >= 0)
    v += img[y0 * w + x0 + 1] * fx * (1 - fy);
  if (x0 >= 0 && y0 + 1 < h)
    v += img[(y0 + 1) * w + x0] * (1 - fx) * fy;
  if (x0 + 1 < w && y0 + 1 < h)
    v += img[(y0 + 1) * w + x0 + 1] * fx * fy;
  return v;
}

static inline float
bilinear_u8 (const uint8_t *img, int w, int h, float x, float y)
{
  int x0 = (int) floorf (x), y0 = (int) floorf (y);
  float fx = x - x0, fy = y - y0, v = 0;

  if (x0 < -1 || y0 < -1 || x0 >= w || y0 >= h)
    return 0;
  if (x0 >= 0 && y0 >= 0)
    v += img[y0 * w + x0] * (1 - fx) * (1 - fy);
  if (x0 + 1 < w && y0 >= 0)
    v += img[y0 * w + x0 + 1] * fx * (1 - fy);
  if (x0 >= 0 && y0 + 1 < h)
    v += img[(y0 + 1) * w + x0] * (1 - fx) * fy;
  if (x0 + 1 < w && y0 + 1 < h)
    v += img[(y0 + 1) * w + x0 + 1] * fx * fy;
  return v;
}

/* How a placement is ranked. power > 0: ncc * overlap^power (0.5 or 1).
 * power < 0: ncc minus what an unrelated finger reaches at that overlap,
 * which grows as the overlap shrinks (a small patch of parallel ridges
 * lines up with almost anything). */
#define ENVELOPE_K 0.08f
static inline float
combine (float ncc, float frac, float power)
{
  if (power < 0)
    return ncc - ENVELOPE_K / (frac > 0.05f ? frac : 0.05f);
  return ncc * (power == 1.0f ? frac : sqrtf (frac));
}

typedef struct
{
  float score, angle, tx, ty;
} Cand;

/* Insert into a list sorted by descending score, dropping near-duplicates. */
static void
cand_insert (Cand *list, int *n, int max, Cand c)
{
  int pos;

  for (int i = 0; i < *n; i++)
    if (fabsf (c.angle - list[i].angle) <= 4 && fabsf (c.tx - list[i].tx) <= 6 &&
        fabsf (c.ty - list[i].ty) <= 6)
      {
        if (c.score <= list[i].score)
          return;
        memmove (&list[i], &list[i + 1], sizeof (Cand) * (size_t) (*n - i - 1));
        (*n)--;
        i--;
      }
  for (pos = 0; pos < *n && list[pos].score >= c.score; pos++)
    ;
  if (pos >= max)
    return;
  if (*n < max)
    (*n)++;
  memmove (&list[pos + 1], &list[pos], sizeof (Cand) * (size_t) (*n - pos - 1));
  list[pos] = c;
}

#define MAX_ANGLES 91
int gx_angle_span = 48;   /* search +-span degrees, in steps of 4 */
#define N_ANGLES (2 * (gx_angle_span / 4) + 1)
#define N_THREADS 6

typedef struct
{
  const GxTarget *t;
  const float    *hi, *hmf;
  float           area, rms, min_overlap, power;
  int             next;          /* next angle index to take */
  pthread_mutex_t lock;
  Cand            top[MAX_ANGLES][3];
} CoarseJob;

/* One rotation of the half-resolution touch against the map, all shifts. */
static void
coarse_angle (CoarseJob *job, int ai, Cx *z)
{
  const GxTarget *t = job->t;
  int ang = -gx_angle_span + 4 * ai;
  float c = cosf (ang * PI_F / 180), s = sinf (ang * PI_F / 180);
  float hcx = (HW - 1) / 2.0f, hcy = (HH - 1) / 2.0f;
  Cand *top = job->top[ai];

  for (int k = 0; k < 3; k++)
    {
      top[k].score = -8;
      top[k].angle = top[k].tx = top[k].ty = 0;
    }
  /* z = rotated touch + i * rotated mask: one FFT carries both. */
  memset (z, 0, sizeof (Cx) * NF * NF);
  for (int y = 0; y < HH; y++)
    for (int x = 0; x < HW; x++)
      {
        float ox = x - hcx, oy = y - hcy;
        float sxp = c * ox + s * oy + hcx, syp = -s * ox + c * oy + hcy;
        float mm = bilinear (job->hmf, HW, HH, sxp, syp) > 0.9f ? 1.0f : 0.0f;

        z[y * NF + x].re = mm ? bilinear (job->hi, HW, HH, sxp, syp) : 0;
        z[y * NF + x].im = mm;
      }
  fft2 (z, -1, HH);
  /* With Z the spectrum of z: Fp[k] = (Z[k] + conj(Z[-k])) / 2 and
   * Fm[k] = (Z[k] - conj(Z[-k])) / 2i. Wanted:
   * IFFT (Fimg conj(Fp) + i Fmask conj(Fm)) = correlation + i overlap. */
  for (int ky = 0; ky <= NF / 2; ky++)
    for (int kx = 0; kx < NF; kx++)
      {
        int i = ky * NF + kx, j = ((NF - ky) % NF) * NF + (NF - kx) % NF;
        Cx a, bq;

        if (j < i)
          continue;     /* each conjugate pair once: it is rewritten in place */
        a = z[i];
        bq = z[j];
        {
          Cx fp = { (a.re + bq.re) / 2, (a.im - bq.im) / 2 };
          Cx fm = { (a.im + bq.im) / 2, (bq.re - a.re) / 2 };
          Cx fpj = { (bq.re + a.re) / 2, (bq.im - a.im) / 2 };
          Cx fmj = { (bq.im + a.im) / 2, (a.re - bq.re) / 2 };
          Cx ti = t->f_img[i], tm = t->f_mask[i], tij = t->f_img[j], tmj = t->f_mask[j];
          Cx A = { ti.re * fp.re + ti.im * fp.im, ti.im * fp.re - ti.re * fp.im };
          Cx B = { tm.re * fm.re + tm.im * fm.im, tm.im * fm.re - tm.re * fm.im };
          Cx Aj = { tij.re * fpj.re + tij.im * fpj.im, tij.im * fpj.re - tij.re * fpj.im };
          Cx Bj = { tmj.re * fmj.re + tmj.im * fmj.im, tmj.im * fmj.re - tmj.re * fmj.im };

          z[i].re = A.re - B.im;
          z[i].im = A.im + B.re;
          z[j].re = Aj.re - Bj.im;
          z[j].im = Aj.im + Bj.re;
        }
      }
  fft2 (z, +1, NF);
  for (int iy = 0; iy < NF; iy++)
    for (int ix = 0; ix < NF; ix++)
      {
        float num = z[iy * NF + ix].re / (NF * NF), ovl = z[iy * NF + ix].im / (NF * NF);
        float frac, sc;

        if (ovl < job->min_overlap * (float) (HW * HH))
          continue;
        frac = ovl / (float) (HW * HH);
        if (frac > 1)
          frac = 1;
        sc = combine (num / ((ovl > 1 ? ovl : 1) * t->h_rms * job->rms), frac, job->power);
        if (sc > top[2].score)
          {
            Cand cnd = { sc, (float) ang,
                         2.0f * (ix < NF / 2 ? ix : ix - NF),
                         2.0f * (iy < NF / 2 ? iy : iy - NF) };
            int k = 2;

            while (k > 0 && top[k - 1].score < sc)
              {
                top[k] = top[k - 1];
                k--;
              }
            top[k] = cnd;
          }
      }
}

static void *
coarse_worker (void *arg)
{
  CoarseJob *job = arg;
  Cx *z = malloc (sizeof (Cx) * NF * NF);

  for (;;)
    {
      int ai;

      pthread_mutex_lock (&job->lock);
      ai = job->next++;
      pthread_mutex_unlock (&job->lock);
      if (ai >= N_ANGLES)
        break;
      coarse_angle (job, ai, z);
    }
  free (z);
  return NULL;
}

static int
coarse (const GxView *v, const GxTarget *t, float min_overlap, float power, Cand *out)
{
  float *hi = malloc (sizeof (float) * HW * HH), *hmf = malloc (sizeof (float) * HW * HH);
  uint8_t *hm = malloc (HW * HH);
  CoarseJob job = { .t = t, .hi = hi, .hmf = hmf, .min_overlap = min_overlap, .power = power };
  pthread_t th[N_THREADS];
  double e = 0;
  int n = 0, started = 0;

  half_res (v->img, v->mask, W, H, hi, hm);
  for (int i = 0; i < HW * HH; i++)
    {
      hmf[i] = hm[i];
      if (hm[i])
        {
          job.area += 1;
          e += hi[i] * hi[i];
        }
    }
  if (job.area >= 1)
    {
      job.rms = (float) sqrt (e / job.area);
      if (job.rms < 1e-3f)
        job.rms = 1.0f;
      pthread_mutex_init (&job.lock, NULL);
      for (int i = 0; i < N_THREADS - 1; i++)
        if (pthread_create (&th[started], NULL, coarse_worker, &job) == 0)
          started++;
      coarse_worker (&job);
      for (int i = 0; i < started; i++)
        pthread_join (th[i], NULL);
      pthread_mutex_destroy (&job.lock);
      for (int ai = 0; ai < N_ANGLES; ai++)
        for (int k = 0; k < 3; k++)
          if (job.top[ai][k].score > -7)
            cand_insert (out, &n, KEEP, job.top[ai][k]);
    }
  free (hi);
  free (hmf);
  free (hm);
  return n;
}

/* Masked NCC of the touch placed on the map. */
static float
exact (const GxView *v, const GxMap *map, float ang, float tx, float ty, int *count, int sparse)
{
  float c = cosf (ang * PI_F / 180), s = sinf (ang * PI_F / 180);
  double spt = 0, spp = 0, stt = 0;
  int n = 0;

  for (int y = 0; y < H; y++)
    {
      float py = y - CYF;

      for (int x = 0; x < W; x++)
        {
          float px, mx, my, tv, pv;

          if (!v->mask[y * W + x] || (sparse && ((x ^ y) & 1)))
            continue;
          px = x - CXF;
          mx = c * px - s * py + CXF + tx;
          my = s * px + c * py + CYF + ty;
          if (bilinear_u8 (map->mask, GX_MAP, GX_MAP, mx, my) <= 0.9f)
            continue;
          tv = bilinear (map->img, GX_MAP, GX_MAP, mx, my);
          pv = v->img[y * W + x];
          spt += pv * tv;
          spp += pv * pv;
          stt += tv * tv;
          n++;
        }
    }
  if (sparse)
    n *= 2;
  *count = n;
  if (n < 200)
    return 0;
  return (float) (spt / sqrt (spp * stt > 1e-6 ? spp * stt : 1e-6));
}

/* Skin stretches: after the rigid placement, let each tile of the touch
 * slide by up to EL_R pixels on its own and correlate again. */
int gx_el_tiles = 2, gx_el_r = 3, gx_el_min = 600;
#define EL_TILES gx_el_tiles
#define EL_R gx_el_r
static float
elastic (const GxView *v, const GxMap *map, float ang, float tx, float ty)
{
  float c = cosf (ang * PI_F / 180), s = sinf (ang * PI_F / 180);
  double spt = 0, spp = 0, stt = 0;
  int tw = (W + EL_TILES - 1) / EL_TILES, th = (H + EL_TILES - 1) / EL_TILES;

  for (int ty0 = 0; ty0 < H; ty0 += th)
    for (int tx0 = 0; tx0 < W; tx0 += tw)
      {
        double b_pt = 0, b_pp = 0, b_tt = 0, b_ncc = -2;

        for (int dy = -EL_R; dy <= EL_R; dy++)
          for (int dx = -EL_R; dx <= EL_R; dx++)
            {
              double pt = 0, pp = 0, tt = 0, ncc;
              int n = 0;

              for (int y = ty0; y < ty0 + th && y < H; y++)
                for (int x = tx0; x < tx0 + tw && x < W; x++)
                  {
                    float px, py, mx, my, tv, pv;

                    if (!v->mask[y * W + x])
                      continue;
                    px = x - CXF;
                    py = y - CYF;
                    mx = c * px - s * py + CXF + tx + dx;
                    my = s * px + c * py + CYF + ty + dy;
                    if (bilinear_u8 (map->mask, GX_MAP, GX_MAP, mx, my) <= 0.9f)
                      continue;
                    tv = bilinear (map->img, GX_MAP, GX_MAP, mx, my);
                    pv = v->img[y * W + x];
                    pt += pv * tv;
                    pp += pv * pv;
                    tt += tv * tv;
                    n++;
                  }
              if (n < gx_el_min)
                continue;
              ncc = pt / sqrt (pp * tt > 1e-6 ? pp * tt : 1e-6);
              /* a small pull towards no shift, so ties do not wander */
              ncc -= 0.004 * (dx * dx + dy * dy);
              if (ncc > b_ncc)
                {
                  b_ncc = ncc;
                  b_pt = pt;
                  b_pp = pp;
                  b_tt = tt;
                }
            }
        spt += b_pt;
        spp += b_pp;
        stt += b_tt;
      }
  return (float) (spt / sqrt (spp * stt > 1e-6 ? spp * stt : 1e-6));
}

typedef struct
{
  float score, ncc, frac, ang, tx, ty;
} Fine;

static Fine
score_at (const GxView *v, const GxMap *map, float ang, float tx, float ty, float min_overlap, float power, int sparse)
{
  int n;
  Fine f = { -9, 0, 0, ang, tx, ty };

  f.ncc = exact (v, map, ang, tx, ty, &n, sparse);
  f.frac = (float) n / (float) GX_PIXELS;
  if (f.frac > 1)
    f.frac = 1;
  if (f.frac >= min_overlap)
    f.score = combine (f.ncc, f.frac, power);
  return f;
}

/* Hill-climb angle and shift from a starting placement, on every other
 * pixel; the result is then scored on all of them. */
static Fine
fine (const GxView *v, const GxMap *map, Fine best, float min_overlap, float power)
{
  static const float steps[3] = { 2.0f, 1.0f, 0.5f };

  for (int si = 0; si < 3; si++)
    {
      float st = steps[si];
      int improved = 1, guard = 0;

      while (improved && guard++ < 40)
        {
          const float d[6][3] = { { st, 0, 0 }, { -st, 0, 0 }, { 0, st, 0 }, { 0, -st, 0 }, { 0, 0, st }, { 0, 0, -st } };
          Fine at = best;

          improved = 0;
          for (int k = 0; k < 6; k++)
            {
              Fine r = score_at (v, map, at.ang + d[k][0], at.tx + d[k][1], at.ty + d[k][2], min_overlap, power, 1);

              if (r.score > best.score + 1e-4f)
                {
                  best = r;
                  improved = 1;
                }
            }
        }
    }
  return score_at (v, map, best.ang, best.tx, best.ty, min_overlap, power, 0);
}

static int
cmp_fine (const void *a, const void *b)
{
  float x = ((const Fine *) a)->score, y = ((const Fine *) b)->score;

  return (x < y) - (x > y);
}

void
gx_match_map (const GxView *v, const GxTarget *t, float min_overlap, float power, GxMatch *out)
{
  Cand cands[KEEP];
  Fine start[KEEP];
  int n;

  memset (out, 0, sizeof *out);
  out->score = -9;
  if (v->area < 1500 || t->map->area < 1500)
    return;
  n = coarse (v, t, min_overlap * 0.8f, power, cands);
  /* A first short climb for every candidate, a full one for the best three. */
  for (int i = 0; i < n; i++)
    {
      Fine f = score_at (v, t->map, cands[i].angle, cands[i].tx, cands[i].ty, min_overlap * 0.8f, power, 1);
      const float d[6][3] = { { 2, 0, 0 }, { -2, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };

      for (int k = 0; k < 6; k++)
        {
          Fine r = score_at (v, t->map, cands[i].angle + d[k][0], cands[i].tx + d[k][1], cands[i].ty + d[k][2],
                             min_overlap * 0.8f, power, 1);

          if (r.score > f.score)
            f = r;
        }
      start[i] = f;
    }
  qsort (start, (size_t) n, sizeof (Fine), cmp_fine);
  for (int i = 0; i < n && i < 3; i++)
    {
      Fine f = fine (v, t->map, start[i], min_overlap, power);

      if (f.score > out->score)
        {
          out->score = f.score;
          out->ncc = f.ncc;
          out->overlap = f.frac;
          out->angle = f.ang;
          out->tx = f.tx;
          out->ty = f.ty;
        }
    }
  if (out->score > -9)
    out->ncc_el = elastic (v, t->map, out->angle, out->tx, out->ty);
}

/* How far a placement stands above what unrelated fingers reach. */
float
gx_margin (const GxMatch *m)
{
  return m->ncc_el - ENVELOPE_K / (m->overlap > 0.05f ? m->overlap : 0.05f);
}

void
gx_match (const GxView *v, const GxTemplate *tpl, GxMatch *out)
{
  memset (out, 0, sizeof *out);
  out->score = -9;
  for (int i = 0; i < tpl->n_maps; i++)
    {
      GxTarget *t = gx_target_new (&tpl->maps[i]);
      GxMatch m;

      gx_match_map (v, t, 0.25f, -1.0f, &m);
      gx_target_free (t);
      if (m.score > -9 && (out->score <= -9 || gx_margin (&m) > gx_margin (out)))
        {
          *out = m;
          out->map = i;
        }
    }
}

/* Decision. Measured on this laptop's sensor: unrelated (mirrored) prints
 * reach a margin of 0.46 at most over 76 trials, the owner's touches that
 * land on the enrolled area sit at 0.64-0.81. */
int
gx_accept (const GxMatch *m)
{
  return m->score > -9 && gx_margin (m) >= 0.58f;
}

int
gx_confident (const GxMatch *m)
{
  return m->score > -9 && gx_margin (m) >= 0.66f && m->overlap >= 0.35f;
}

/* ------------------------------------------------------------------ maps */

int
gx_map_add (GxMap *map, const GxView *v, float ang, float tx, float ty)
{
  static float mf[GX_PIXELS];
  float c = cosf (ang * PI_F / 180), s = sinf (ang * PI_F / 180);
  int added = 0;
  float r = 0.5f * sqrtf ((float) (W * W + H * H)) + 2;
  int x0 = (int) (CXF + tx - r), x1 = (int) (CXF + tx + r), y0 = (int) (CYF + ty - r), y1 = (int) (CYF + ty + r);

  for (int i = 0; i < GX_PIXELS; i++)
    mf[i] = v->mask[i];
  if (x0 < 0)
    x0 = 0;
  if (y0 < 0)
    y0 = 0;
  if (x1 >= GX_MAP)
    x1 = GX_MAP - 1;
  if (y1 >= GX_MAP)
    y1 = GX_MAP - 1;
  for (int y = y0; y <= y1; y++)
    for (int x = x0; x <= x1; x++)
      {
        float ux, uy, px, py;
        int i = y * GX_MAP + x;

        if (map->mask[i])
          continue;
        ux = x - CXF - tx;
        uy = y - CYF - ty;
        px = c * ux + s * uy + CXF;
        py = -s * ux + c * uy + CYF;
        if (bilinear (mf, W, H, px, py) <= 0.9f)
          continue;
        map->img[i] = bilinear (v->img, W, H, px, py);
        map->mask[i] = 1;
        added++;
      }
  map->area += added;
  return added;
}

void
gx_template_init (GxTemplate *tpl)
{
  memset (tpl, 0, sizeof *tpl);
}

static void
seed_map (GxMap *map, const GxView *v)
{
  memset (map, 0, sizeof *map);
  gx_map_add (map, v, 0, (GX_MAP - W) / 2.0f, (GX_MAP - H) / 2.0f);
}

/* Try to place a view on any map of the template. Returns pixels added, or
 * -1 when it fits none. Placing a touch wrongly would spoil the map, so this
 * asks for a clear fit. */
static int
place (GxTemplate *tpl, const GxView *v)
{
  GxMatch best = { .score = -9 };

  for (int i = 0; i < tpl->n_maps; i++)
    {
      GxTarget *t = gx_target_new (&tpl->maps[i]);
      GxMatch m;

      gx_match_map (v, t, 0.30f, 0.5f, &m);
      gx_target_free (t);
      if (m.score > best.score)
        {
          best = m;
          best.map = i;
        }
    }
  if (best.score >= 0.55f && best.ncc >= 0.70f)
    return gx_map_add (&tpl->maps[best.map], v, best.angle, best.tx, best.ty);
  return -1;
}

/* Touches that did not connect yet may do so now that a map has grown. */
static void
retry_pending (GxEnroll *e)
{
  int progress = 1;

  while (progress)
    {
      progress = 0;
      for (int i = 0; i < e->n_pending; i++)
        if (place (&e->tpl, e->pending[i]) >= 0)
          {
            free (e->pending[i]);
            e->pending[i] = e->pending[--e->n_pending];
            progress = 1;
            i--;
          }
    }
}

GxEnroll *
gx_enroll_new (void)
{
  return calloc (1, sizeof (GxEnroll));
}

void
gx_enroll_free (GxEnroll *e)
{
  if (!e)
    return;
  for (int i = 0; i < e->n_pending; i++)
    free (e->pending[i]);
  free (e);
}

int
gx_enroll_add (GxEnroll *e, const GxView *v)
{
  int added;

  if (v->cover < 0.6f)
    return GX_ENROLL_POOR;
  if (e->tpl.n_maps == 0)
    {
      seed_map (&e->tpl.maps[0], v);
      e->tpl.n_maps = 1;
      return GX_ENROLL_ADDED;
    }
  added = place (&e->tpl, v);
  if (added >= 0)
    {
      if (added > 0)
        retry_pending (e);
      return added >= GX_PIXELS / 20 ? GX_ENROLL_ADDED : GX_ENROLL_SAME;
    }
  if (e->n_pending < GX_MAX_PENDING)
    {
      e->pending[e->n_pending] = malloc (sizeof (GxView));
      memcpy (e->pending[e->n_pending++], v, sizeof (GxView));
    }
  return GX_ENROLL_NEW_PATCH;
}

void
gx_enroll_finish (GxEnroll *e)
{
  /* Whatever never connected becomes its own patch, largest first, and the
   * rest gets a chance to join it. */
  while (e->n_pending && e->tpl.n_maps < GX_MAX_MAPS)
    {
      int big = 0;

      for (int i = 1; i < e->n_pending; i++)
        if (e->pending[i]->area > e->pending[big]->area)
          big = i;
      seed_map (&e->tpl.maps[e->tpl.n_maps++], e->pending[big]);
      free (e->pending[big]);
      e->pending[big] = e->pending[--e->n_pending];
      retry_pending (e);
    }
}

int
gx_template_learn (GxTemplate *tpl, const GxView *v, const GxMatch *m)
{
  if (m->map < 0 || m->map >= tpl->n_maps || !gx_confident (m))
    return 0;
  return gx_map_add (&tpl->maps[m->map], v, m->angle, m->tx, m->ty);
}

/* --------------------------------------------------------- serialisation */

/* "GX5T", version, n_maps; per map: bounding box, then one int8 per pixel
 * inside it (-128 = empty, else value * 40). */
#define TPL_MAGIC 0x54355847u
#define TPL_VERSION 1

uint8_t *
gx_template_pack (const GxTemplate *tpl, size_t *len)
{
  size_t cap = 12 + (size_t) tpl->n_maps * (8 + GX_MAP * GX_MAP), pos = 0;
  uint8_t *buf = malloc (cap);
  uint32_t head[3] = { TPL_MAGIC, TPL_VERSION, (uint32_t) tpl->n_maps };

  if (!buf)
    return NULL;
  memcpy (buf, head, 12);
  pos = 12;
  for (int k = 0; k < tpl->n_maps; k++)
    {
      const GxMap *m = &tpl->maps[k];
      int x0 = GX_MAP, y0 = GX_MAP, x1 = -1, y1 = -1;
      uint16_t box[4];

      for (int y = 0; y < GX_MAP; y++)
        for (int x = 0; x < GX_MAP; x++)
          if (m->mask[y * GX_MAP + x])
            {
              if (x < x0)
                x0 = x;
              if (x > x1)
                x1 = x;
              if (y < y0)
                y0 = y;
              if (y > y1)
                y1 = y;
            }
      if (x1 < 0)
        x0 = y0 = 0, x1 = y1 = -1;
      box[0] = (uint16_t) x0;
      box[1] = (uint16_t) y0;
      box[2] = (uint16_t) (x1 - x0 + 1);
      box[3] = (uint16_t) (y1 - y0 + 1);
      memcpy (buf + pos, box, 8);
      pos += 8;
      for (int y = y0; y <= y1; y++)
        for (int x = x0; x <= x1; x++)
          {
            int i = y * GX_MAP + x;
            float q = m->img[i] * 40.0f;

            buf[pos++] = m->mask[i] ? (uint8_t) (int8_t) lrintf (q > 127 ? 127 : q < -127 ? -127 : q) : 0x80;
          }
    }
  *len = pos;
  return buf;
}

int
gx_template_unpack (GxTemplate *tpl, const uint8_t *data, size_t len)
{
  uint32_t head[3];
  size_t pos = 12;

  memset (tpl, 0, sizeof *tpl);
  if (len < 12)
    return -1;
  memcpy (head, data, 12);
  if (head[0] != TPL_MAGIC || head[1] != TPL_VERSION || head[2] > GX_MAX_MAPS)
    return -1;
  for (uint32_t k = 0; k < head[2]; k++)
    {
      GxMap *m = &tpl->maps[k];
      uint16_t box[4];

      if (pos + 8 > len)
        return -1;
      memcpy (box, data + pos, 8);
      pos += 8;
      if (box[0] + box[2] > GX_MAP || box[1] + box[3] > GX_MAP || pos + (size_t) box[2] * box[3] > len)
        return -1;
      for (int y = box[1]; y < box[1] + box[3]; y++)
        for (int x = box[0]; x < box[0] + box[2]; x++)
          {
            int8_t q = (int8_t) data[pos++];

            if (q != -128)
              {
                m->img[y * GX_MAP + x] = q / 40.0f;
                m->mask[y * GX_MAP + x] = 1;
                m->area++;
              }
          }
    }
  tpl->n_maps = (int) head[2];
  return 0;
}
