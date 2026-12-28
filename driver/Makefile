# SPDX-License-Identifier: LGPL-2.1-or-later
#
# Needs: libfprint-2-tod-dev, libfprint-2-dev, libgusb-dev, libglib2.0-dev,
# libusb-1.0-0-dev, libssl-dev.
#
# SYSROOT=/path builds against development packages unpacked there
# (dpkg-deb -x) instead of installed ones.

CC      ?= gcc
CFLAGS  ?= -O3 -march=x86-64-v3 -g
CFLAGS  += -Wall -Wextra -Wno-unused-parameter -fPIC
MULTIARCH ?= $(shell $(CC) -print-multiarch 2>/dev/null || echo x86_64-linux-gnu)
LIBDIR  ?= /usr/lib/$(MULTIARCH)
SYSROOT ?=

ifeq ($(SYSROOT),)
PKGS      = libfprint-2-tod-1 libfprint-2 gusb gio-2.0 gobject-2.0 glib-2.0
FP_CFLAGS = $(shell pkg-config --cflags $(PKGS))
else
I         = $(SYSROOT)/usr/include
FP_CFLAGS = -I$(I)/glib-2.0 -I$(SYSROOT)/usr/lib/$(MULTIARCH)/glib-2.0/include -I$(I)/gusb-1 \
            -I$(I)/json-glib-1.0 -I$(I)/libfprint-2 -I$(I)/libfprint-2/tod-1 -I/usr/include/libusb-1.0
endif
# Linked by full name: the unversioned links come with the development packages.
FP_LIBS   = $(LIBDIR)/libfprint-2.so.2 $(LIBDIR)/libgusb.so.2 $(LIBDIR)/libgio-2.0.so.0 \
            $(LIBDIR)/libgobject-2.0.so.0 $(LIBDIR)/libglib-2.0.so.0
TOD_LIBS  = $(LIBDIR)/libfprint-2-tod.so.1 $(FP_LIBS)

all: tod/libgx533c-tod.so gx533c gx_eval fp_test

# The driver module.
tod/libgx533c-tod.so: gx_tod.c gx_core.c gx_alg.c gx_core.h gx_alg.h tod.map
	mkdir -p tod
	$(CC) $(CFLAGS) -shared -fvisibility=hidden -Wl,--no-undefined -Wl,--version-script=tod.map \
	  $(FP_CFLAGS) $(LDFLAGS) -o $@.new gx_tod.c gx_core.c gx_alg.c $(TOD_LIBS) -lssl -lcrypto -lm -lpthread
	mv $@.new $@

# Talks to the sensor directly over libusb: info, one frame, touches.
gx533c: gx_cli.c gx_usb.c gx_core.c gx_core.h gx_usb.h
	$(CC) $(CFLAGS) -o $@ gx_cli.c gx_usb.c gx_core.c -lusb-1.0 -lssl -lcrypto -lm

# Runs the matcher on recorded touches.
gx_eval: gx_eval.c gx_alg.c gx_alg.h gx_core.h
	$(CC) $(CFLAGS) -o $@ gx_eval.c gx_alg.c -lm -lpthread

# Drives the module through libfprint, as fprintd would.
fp_test: fp_test.c
	$(CC) $(CFLAGS) $(FP_CFLAGS) -o $@ fp_test.c $(FP_LIBS)

clean:
	rm -rf tod gx533c gx_eval fp_test

.PHONY: all clean
