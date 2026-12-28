/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Copyright (C) 2026 Legolabs srl */
/* Offline check of the matcher on recorded touches.
 *   gx_eval ENROLL.u16 PROBES.u16...
 * Each file is a run of touches: 9504 uint16 of frame, then 9504 of reference. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "gx_alg.h"

static double
now (void)
{
  struct timespec ts;

  clock_gettime (CLOCK_MONOTONIC, &ts);
  return ts.tv_sec + ts.tv_nsec / 1e9;
}

static GxView *
load (const char *path, int *n)
{
  char name[512];
  int flip = 0;
  FILE *f;
  uint16_t buf[2 * GX_PIXELS], tmp[2 * GX_PIXELS];

  snprintf (name, sizeof name, "%s", path);
  if (strlen (name) > 2 && name[strlen (name) - 2] == ':')
    {
      flip = name[strlen (name) - 1];
      name[strlen (name) - 2] = 0;
    }
  f = fopen (name, "rb");
  GxView *v = NULL;

  *n = 0;
  if (!f)
    return NULL;
  while (fread (buf, sizeof buf, 1, f) == 1)
    {
      if (flip)
        {
          memcpy (tmp, buf, sizeof buf);
          for (int k = 0; k < 2; k++)
            for (int y = 0; y < GX_H; y++)
              for (int x = 0; x < GX_W; x++)
                buf[k * GX_PIXELS + y * GX_W + x] =
                  tmp[k * GX_PIXELS + (flip == 'v' ? GX_H - 1 - y : y) * GX_W + (flip == 'h' ? GX_W - 1 - x : x)];
        }
      v = realloc (v, sizeof (GxView) * (size_t) (*n + 1));
      gx_clean (buf, buf + GX_PIXELS, &v[*n]);
      (*n)++;
    }
  fclose (f);
  return v;
}

int
main (int argc, char **argv)
{
  static GxTemplate tpl;
  static const char *names[] = { "added", "same", "new-patch", "poor" };
  int n, verbose = getenv ("GX_VERBOSE") != NULL;
  GxView *v;
  double t0;

  if (argc < 2)
    return 1;
  {
    extern int gx_el_tiles, gx_el_r, gx_el_min;

    if (getenv ("GX_ELT")) gx_el_tiles = atoi (getenv ("GX_ELT"));
    if (getenv ("GX_ELR")) gx_el_r = atoi (getenv ("GX_ELR"));
    if (getenv ("GX_ELM")) gx_el_min = atoi (getenv ("GX_ELM"));
  }
  if (getenv ("GX_SPAN"))
    {
      extern int gx_angle_span;

      gx_angle_span = atoi (getenv ("GX_SPAN"));
    }
  v = load (argv[1], &n);
  {
    GxEnroll *e = gx_enroll_new ();

    t0 = now ();
    for (int i = 0; i < n; i++)
      {
        int r = gx_enroll_add (e, &v[i]);

        if (verbose)
          printf ("enroll %d: cover %.2f contrast %.0f -> %s (pending %d)\n", i, v[i].cover, v[i].contrast, names[r], e->n_pending);
      }
    gx_enroll_finish (e);
    tpl = e->tpl;
    gx_enroll_free (e);
  }
  printf ("enrolled %d touches in %.2fs: %d maps, areas", n, now () - t0, tpl.n_maps);
  for (int i = 0; i < tpl.n_maps; i++)
    printf (" %.1f", (double) tpl.maps[i].area / GX_PIXELS);
  printf (" frames\n");
  free (v);
  {
    size_t len;
    uint8_t *packed = gx_template_pack (&tpl, &len);
    static GxTemplate back;

    printf ("template: %zu bytes, unpack %s\n", len, gx_template_unpack (&back, packed, len) == 0 ? "ok" : "FAILED");
    tpl = back;
    free (packed);
  }
  if (getenv ("GX_FINAL"))
    {
      /* The driver's own path: gx_match, gx_accept, learning. */
      for (int a = 2; a < argc; a++)
        {
          int acc = 0, learned = 0;

          v = load (argv[a], &n);
          printf ("%s:", argv[a]);
          for (int i = 0; i < n; i++)
            {
              GxMatch m;

              gx_match (&v[i], &tpl, &m);
              acc += gx_accept (&m);
              printf (" %s%.2f", gx_accept (&m) ? "+" : "-", gx_margin (&m));
              if (gx_accept (&m) && !strchr (argv[a], ':') && gx_template_learn (&tpl, &v[i], &m) > 0)
                learned++;
            }
          printf ("\n   accepted %d of %d, learned from %d\n", acc, n, learned);
          free (v);
        }
      return 0;
    }
  {
    float power = getenv ("GX_POWER") ? (float) atof (getenv ("GX_POWER")) : 1.0f;
    float minovl = getenv ("GX_MINOVL") ? (float) atof (getenv ("GX_MINOVL")) : 0.30f;
    int learn = getenv ("GX_LEARN") != NULL;

    for (int a = 2; a < argc; a++)
      {
        double sum = 0;

        v = load (argv[a], &n);
        printf ("%s:", argv[a]);
        for (int i = 0; i < n; i++)
          {
            GxMatch best = { .score = -9 };

            t0 = now ();
            for (int k = 0; k < tpl.n_maps; k++)
              {
                GxTarget *t = gx_target_new (&tpl.maps[k]);
                GxMatch m;

                gx_match_map (&v[i], t, minovl, power, &m);
                gx_target_free (t);
                if (m.score > best.score)
                  {
                    best = m;
                    best.map = k;
                  }
              }
            sum += now () - t0;
            printf (" %.2f/%.2f", getenv ("GX_EL") ? best.ncc_el : best.ncc, best.overlap);
            if (learn && best.ncc >= 0.75f && best.overlap >= 0.35f)
              gx_map_add (&tpl.maps[best.map], &v[i], best.angle, best.tx, best.ty);
          }
        printf ("\n   (ncc/overlap, %.0f ms per match)\n", n ? sum / n * 1000 : 0);
        free (v);
      }
  }
  return 0;
}
