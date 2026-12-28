/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Copyright (C) 2026 Legolabs srl */
/*
 * Goodix 27c6:533c (GF5288 sensor behind a GM168SEC MCU) - sensor session.
 *
 * Blocking code over an abstract byte transport, so the same session runs
 * under libusb in the test tool and under GUsb inside libfprint.
 *
 * Nothing here writes to the sensor's flash: no firmware and no PSK commands
 * exist in this driver. The configuration it uploads lives in the MCU's RAM.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#define GX_W 108
#define GX_H 88
#define GX_PIXELS (GX_W * GX_H)
#define GX_AREAS 12

enum {
  GX_OK = 0,
  GX_ERR_IO = -1,        /* transport failed */
  GX_ERR_TIMEOUT = -2,   /* nothing came in time */
  GX_ERR_PROTO = -3,     /* the sensor said something unexpected */
  GX_ERR_CANCELLED = -4, /* the caller's stop flag went up */
  GX_ERR_UNSUPPORTED = -5, /* firmware or key this driver does not handle */
  GX_ERR_BUSY = -6,      /* the sensor was not free when it had to be */
};

typedef struct
{
  void *ctx;
  /* Write all of buf. Returns GX_OK or an error. */
  int (*write) (void          *ctx,
                const uint8_t *buf,
                size_t         len,
                unsigned       timeout_ms);
  /* Read up to max bytes. Returns the count, GX_ERR_TIMEOUT, or an error. */
  int (*read) (void    *ctx,
               uint8_t *buf,
               size_t   max,
               unsigned timeout_ms);
  /* Non-zero when the current operation should stop. May be NULL. */
  int (*stop) (void *ctx);
} GxIo;

typedef struct
{
  uint16_t tcode, delta_fdt, delta_down, delta_up, dac_h, dac_l;
} GxCalib;

typedef struct _GxSensor GxSensor;

GxSensor   *gx_sensor_new (const GxIo *io);
void        gx_sensor_free (GxSensor *s);
/* Last error, in words. */
const char *gx_sensor_error (const GxSensor *s);
const char *gx_sensor_firmware (const GxSensor *s);
const GxCalib *gx_sensor_calib (const GxSensor *s);

/* Bring the sensor up: firmware and key check, sensor reset, OTP, secure
 * channel, configuration. Safe to call again to start over. */
int gx_sensor_open (GxSensor *s);
/* Put the sensor to sleep (best effort). */
void gx_sensor_sleep (GxSensor *s);

/* The 12 touch areas right now. */
int gx_sensor_read_areas (GxSensor *s,
                          uint16_t  areas[GX_AREAS]);
/* Idle (no finger) reference of the touch areas. set: restore a saved one. */
void gx_sensor_get_idle (const GxSensor *s,
                         uint16_t        areas[GX_AREAS]);
void gx_sensor_set_idle (GxSensor      *s,
                         const uint16_t areas[GX_AREAS]);
/* Bit mask of touched areas for a reading, against the idle reference. */
unsigned gx_sensor_touched (const GxSensor *s,
                            const uint16_t  areas[GX_AREAS]);

/* Wait for a finger. timeout_ms < 0 waits until stopped. */
int gx_sensor_wait_down (GxSensor *s,
                         int       timeout_ms);
/* Wait until no area is touched. */
int gx_sensor_wait_up (GxSensor *s,
                       int       timeout_ms);

/* One frame of GX_PIXELS 12-bit pixels. finger: a live finger frame at the
 * high gain; otherwise the no-finger reference frame at the low gain. */
int gx_sensor_frame (GxSensor *s,
                     int       finger,
                     uint16_t *px);
