/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Copyright (C) 2026 Legolabs srl */
/* libusb transport for the test tool. */
#include "gx_usb.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>

#include <libusb-1.0/libusb.h>

struct _GxUsb
{
  libusb_context       *ctx;
  libusb_device_handle *h;
};

static volatile sig_atomic_t gx_stop_flag;

static void
on_signal (int sig)
{
  (void) sig;
  gx_stop_flag = 1;
}

static int
io_write (void *ctx, const uint8_t *buf, size_t len, unsigned timeout_ms)
{
  GxUsb *u = ctx;
  int done = 0;
  int r = libusb_bulk_transfer (u->h, 0x01, (unsigned char *) buf, (int) len, &done, timeout_ms);

  return (r == 0 && done == (int) len) ? GX_OK : GX_ERR_IO;
}

static int
io_read (void *ctx, uint8_t *buf, size_t max, unsigned timeout_ms)
{
  GxUsb *u = ctx;
  int done = 0;
  int r = libusb_bulk_transfer (u->h, 0x83, buf, (int) max, &done, timeout_ms);

  if (done > 0)
    return done;
  if (r == LIBUSB_ERROR_TIMEOUT || r == 0)
    return GX_ERR_TIMEOUT;
  return GX_ERR_IO;
}

static int
io_stop (void *ctx)
{
  (void) ctx;
  return gx_stop_flag;
}

GxUsb *
gx_usb_open (char *err, size_t errlen)
{
  GxUsb *u = calloc (1, sizeof *u);
  int r;

  if (libusb_init (&u->ctx) != 0)
    {
      snprintf (err, errlen, "libusb init failed");
      free (u);
      return NULL;
    }
  u->h = libusb_open_device_with_vid_pid (u->ctx, 0x27c6, 0x533c);
  if (!u->h)
    {
      snprintf (err, errlen, "sensor 27c6:533c not found or not accessible");
      libusb_exit (u->ctx);
      free (u);
      return NULL;
    }
  libusb_set_auto_detach_kernel_driver (u->h, 1);
  r = libusb_claim_interface (u->h, 0);
  if (r != 0)
    {
      snprintf (err, errlen, "cannot claim the sensor (%s): is fprintd using it?", libusb_error_name (r));
      libusb_close (u->h);
      libusb_exit (u->ctx);
      free (u);
      return NULL;
    }
  signal (SIGINT, on_signal);
  signal (SIGTERM, on_signal);
  return u;
}

void
gx_usb_close (GxUsb *u)
{
  if (!u)
    return;
  libusb_release_interface (u->h, 0);
  libusb_close (u->h);
  libusb_exit (u->ctx);
  free (u);
}

void
gx_usb_io (GxUsb *u, GxIo *io)
{
  io->ctx = u;
  io->write = io_write;
  io->read = io_read;
  io->stop = io_stop;
}
