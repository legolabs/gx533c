/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Copyright (C) 2026 Legolabs srl */
/* Test tool for the 533c sensor session: gx533c info | frame FILE | touch [N] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "gx_core.h"
#include "gx_usb.h"

static double
now (void)
{
  struct timespec ts;

  clock_gettime (CLOCK_MONOTONIC, &ts);
  return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void
stats (const uint16_t *px, double *mean, double *sat)
{
  double sum = 0;
  int nsat = 0;

  for (int i = 0; i < GX_PIXELS; i++)
    {
      sum += px[i];
      nsat += px[i] >= 4090;
    }
  *mean = sum / GX_PIXELS;
  *sat = (double) nsat / GX_PIXELS;
}

static int
write_pgm16 (const char *path, const uint16_t *px)
{
  FILE *f = fopen (path, "wb");

  if (!f)
    return -1;
  fprintf (f, "P5\n%d %d\n4095\n", GX_W, GX_H);
  for (int i = 0; i < GX_PIXELS; i++)
    {
      fputc (px[i] >> 8, f);
      fputc (px[i] & 0xff, f);
    }
  return fclose (f);
}

int
main (int argc, char **argv)
{
  const char *cmd = argc > 1 ? argv[1] : "info";
  char err[200];
  GxUsb *usb = gx_usb_open (err, sizeof err);
  GxIo io;
  GxSensor *s;
  uint16_t px[GX_PIXELS], areas[GX_AREAS];
  double t0, mean, sat;
  int r, rc = 1;

  if (!usb)
    {
      fprintf (stderr, "%s\n", err);
      return 1;
    }
  gx_usb_io (usb, &io);
  s = gx_sensor_new (&io);
  t0 = now ();
  if ((r = gx_sensor_open (s)) != GX_OK)
    {
      fprintf (stderr, "open failed (%d): %s\n", r, gx_sensor_error (s));
      goto out;
    }
  {
    const GxCalib *c = gx_sensor_calib (s);

    printf ("open ok in %.0f ms, firmware %s\n", (now () - t0) * 1000, gx_sensor_firmware (s));
    printf ("calibration: tcode=0x%x delta_down=%u delta_up=%u dac_h=0x%x dac_l=0x%x\n",
            c->tcode, c->delta_down, c->delta_up, c->dac_h, c->dac_l);
  }
  if ((r = gx_sensor_read_areas (s, areas)) != GX_OK)
    goto fail;
  printf ("areas:");
  for (int i = 0; i < GX_AREAS; i++)
    printf (" %u", areas[i]);
  printf ("\n");
  gx_sensor_set_idle (s, areas);

  if (!strcmp (cmd, "frame") && argc > 2)
    {
      t0 = now ();
      if ((r = gx_sensor_frame (s, 0, px)) != GX_OK)
        goto fail;
      stats (px, &mean, &sat);
      printf ("reference frame in %.0f ms: mean %.0f, saturated %.1f%%\n", (now () - t0) * 1000, mean, sat * 100);
      write_pgm16 (argv[2], px);
    }
  else if (!strcmp (cmd, "touch"))
    {
      int n = argc > 2 ? atoi (argv[2]) : 3;

      for (int i = 0; i < n; i++)
        {
          printf ("touch %d/%d: waiting for a finger...\n", i + 1, n);
          fflush (stdout);
          if ((r = gx_sensor_wait_down (s, 20000)) != GX_OK)
            goto fail;
          t0 = now ();
          for (int k = 0; k < 3; k++)
            {
              if ((r = gx_sensor_frame (s, 1, px)) != GX_OK)
                goto fail;
              stats (px, &mean, &sat);
              printf ("  frame %d at %.0f ms: mean %.0f, saturated %.1f%%\n", k, (now () - t0) * 1000, mean, sat * 100);
            }
          if ((r = gx_sensor_wait_up (s, 10000)) != GX_OK)
            goto fail;
        }
    }
  gx_sensor_sleep (s);
  rc = 0;
  goto out;
fail:
  fprintf (stderr, "failed (%d): %s\n", r, r == GX_ERR_TIMEOUT ? "timeout" : gx_sensor_error (s));
out:
  gx_sensor_free (s);
  gx_usb_close (usb);
  return rc;
}
