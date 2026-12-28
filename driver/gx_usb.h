/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Copyright (C) 2026 Legolabs srl */
/* libusb transport for the test tool. */
#pragma once
#include "gx_core.h"

typedef struct _GxUsb GxUsb;

GxUsb *gx_usb_open (char *err, size_t errlen);
void   gx_usb_close (GxUsb *u);
void   gx_usb_io (GxUsb *u, GxIo *io);
