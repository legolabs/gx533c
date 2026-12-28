/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Copyright (C) 2026 Legolabs srl */
/* Drives the driver through libfprint's public API, as fprintd would.
 *   fp_test info | enroll FILE | verify FILE [N] | identify FILE... | cancel
 * Run with FP_TOD_DRIVERS_DIR pointing at the directory of the module. */
#include <fprint.h>
#include <glib-unix.h>
#include <glib/gstdio.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
on_enroll (FpDevice *dev, gint stage, FpPrint *print, gpointer data, GError *error)
{
  if (error)
    printf ("  [%d/%d] again: %s\n", stage, fp_device_get_nr_enroll_stages (dev), error->message);
  else
    printf ("  [%d/%d] ok\n", stage, fp_device_get_nr_enroll_stages (dev));
  fflush (stdout);
}

static FpPrint *
load_print (const char *path)
{
  g_autofree char *buf = NULL;
  g_autoptr(GError) error = NULL;
  gsize len;
  FpPrint *p;

  if (!g_file_get_contents (path, &buf, &len, &error))
    g_error ("%s", error->message);
  p = fp_print_deserialize ((guchar *) buf, len, &error);
  if (!p)
    g_error ("%s: %s", path, error->message);
  return p;
}

static gboolean
cancel_later (gpointer data)
{
  printf ("cancelling...\n");
  g_cancellable_cancel (data);
  return G_SOURCE_REMOVE;
}

static GCancellable *serve_cancel;
static gboolean serve_hup;

/* The controlling program went away: let go of the sensor. */
static gboolean
on_stdin_hup (gint fd, GIOCondition cond, gpointer data)
{
  serve_hup = TRUE;
  g_cancellable_cancel (serve_cancel);
  return G_SOURCE_REMOVE;
}

/* Nobody touched the sensor for two minutes. */
static gboolean
on_idle_too_long (gpointer data)
{
  g_cancellable_cancel (serve_cancel);
  *(guint *) data = 0;
  return G_SOURCE_REMOVE;
}

/* ---- serve: commands on stdin, answers on lines starting with "@" ----
 *   enroll PATH | verify N PATH | identify N DIR | delete PATH | quit
 * The device is opened for each command and closed after it. */
static void
say (const char *fmt, ...)
{
  va_list ap;

  va_start (ap, fmt);
  fputs ("@ ", stdout);
  vprintf (fmt, ap);
  fputc ('\n', stdout);
  fflush (stdout);
  va_end (ap);
}

static void
on_enroll_serve (FpDevice *dev, gint stage, FpPrint *print, gpointer data, GError *error)
{
  say ("E %d %d %s", stage, fp_device_get_nr_enroll_stages (dev), error ? error->message : "ok");
}

static void
gather (const char *dir, FpDevice *dev, GPtrArray *out)
{
  g_autoptr(GDir) d = g_dir_open (dir, 0, NULL);
  const char *name;

  while (d && (name = g_dir_read_name (d)))
    {
      g_autofree char *path = g_build_filename (dir, name, NULL);
      g_autofree char *buf = NULL;
      gsize len;

      if (g_file_test (path, G_FILE_TEST_IS_DIR))
        gather (path, dev, out);
      else if (g_file_get_contents (path, &buf, &len, NULL))
        {
          FpPrint *p = fp_print_deserialize ((guchar *) buf, len, NULL);

          if (p && fp_print_compatible (p, dev))
            g_ptr_array_add (out, p);
          else
            g_clear_object (&p);
        }
    }
}

static void
attempts (FpDevice *dev, int n, GPtrArray *gallery)
{
  gboolean can_identify = fp_device_has_feature (dev, FP_DEVICE_FEATURE_IDENTIFY);
  FpPrint *one = g_ptr_array_index (gallery, 0);

  for (guint i = 0; i < gallery->len; i++)
    if (fp_print_get_finger (g_ptr_array_index (gallery, i)) == FP_FINGER_RIGHT_INDEX)
      one = g_ptr_array_index (gallery, i);
  for (int i = 0; i < n; i++)
    {
      g_autoptr(GError) error = NULL;
      g_autoptr(FpPrint) match = NULL;
      gboolean matched = FALSE, ok;
      gint64 t0;

      guint idle = g_timeout_add_seconds (120, on_idle_too_long, &idle);

      say ("T %d %d", i + 1, n);
      t0 = g_get_monotonic_time ();
      if (gallery->len > 1 && can_identify)
        {
          ok = fp_device_identify_sync (dev, gallery, serve_cancel, NULL, NULL, &match, NULL, &error);
          matched = match != NULL;
        }
      else
        {
          ok = fp_device_verify_sync (dev, one, serve_cancel, NULL, NULL, &matched, NULL, &error);
        }
      if (idle)
        g_source_remove (idle);
      if (!ok)
        say ("R %s %d %s", error->domain == FP_DEVICE_RETRY ? "retry" : "error",
             (int) ((g_get_monotonic_time () - t0) / 1000), error->message);
      else
        say ("R %s %d", matched ? "match" : "nomatch", (int) ((g_get_monotonic_time () - t0) / 1000));
      if (!ok && error->domain != FP_DEVICE_RETRY)
        break;
    }
}

static int
serve (FpDevice *dev)
{
  char line[2048];

  serve_cancel = g_cancellable_new ();
  g_unix_fd_add (0, G_IO_HUP | G_IO_ERR, on_stdin_hup, NULL);
  say ("READY %s identify=%d stages=%d", fp_device_get_driver (dev),
       fp_device_has_feature (dev, FP_DEVICE_FEATURE_IDENTIFY), fp_device_get_nr_enroll_stages (dev));
  while (fgets (line, sizeof line, stdin))
    {
      g_auto(GStrv) a = g_strsplit (g_strstrip (line), " ", 3);
      g_autoptr(GError) error = NULL;
      guint na = g_strv_length (a);

      if (na == 0)
        continue;
      if (!strcmp (a[0], "quit"))
        break;
      if (!fp_device_open_sync (dev, NULL, &error))
        {
          say ("OPENFAIL %s", error->message);
          say ("DONE");
          continue;
        }
      if (!strcmp (a[0], "enroll") && na == 2)
        {
          g_autoptr(FpPrint) tpl = fp_print_new (dev);
          g_autoptr(FpPrint) print = NULL;
          g_autofree guchar *data = NULL;
          gsize len;

          fp_print_set_finger (tpl, FP_FINGER_RIGHT_INDEX);
          fp_print_set_username (tpl, "confronto");
          say ("E 0 %d ok", fp_device_get_nr_enroll_stages (dev));
          print = fp_device_enroll_sync (dev, g_object_ref (tpl), serve_cancel, on_enroll_serve, NULL, &error);
          if (print && fp_print_serialize (print, &data, &len, &error) &&
              g_file_set_contents_full (a[1], (char *) data, len, G_FILE_SET_CONTENTS_CONSISTENT, 0600, &error))
            say ("ENROLLED %zu", len);
          else
            say ("FAILED %s", error ? error->message : "?");
        }
      else if ((!strcmp (a[0], "verify") || !strcmp (a[0], "identify")) && na == 3)
        {
          g_autoptr(GPtrArray) gallery = g_ptr_array_new_with_free_func (g_object_unref);

          if (!strcmp (a[0], "verify"))
            g_ptr_array_add (gallery, load_print (a[2]));
          else
            gather (a[2], dev, gallery);
          say ("G %u", gallery->len);
          if (gallery->len)
            attempts (dev, atoi (a[1]), gallery);
        }
      else if (!strcmp (a[0], "delete") && na == 2)
        {
          g_autoptr(FpPrint) print = load_print (a[1]);

          if (!fp_device_has_feature (dev, FP_DEVICE_FEATURE_STORAGE_DELETE))
            say ("DELETED not-needed");
          else if (fp_device_delete_print_sync (dev, print, NULL, &error))
            say ("DELETED ok");
          else
            say ("DELETED failed %s", error->message);
        }
      g_clear_error (&error);
      if (!fp_device_close_sync (dev, NULL, &error))
        say ("CLOSEFAIL %s", error->message);
      say ("DONE");
      if (serve_hup)
        break;
      if (g_cancellable_is_cancelled (serve_cancel))
        {
          g_object_unref (serve_cancel);
          serve_cancel = g_cancellable_new ();
        }
    }
  return 0;
}

int
main (int argc, char **argv)
{
  g_autoptr(FpContext) ctx = fp_context_new ();
  g_autoptr(GError) error = NULL;
  GPtrArray *devices = fp_context_get_devices (ctx);
  const char *cmd = argc > 1 ? argv[1] : "info";
  const char *want = g_getenv ("FP_TEST_DRIVER") ? g_getenv ("FP_TEST_DRIVER") : "gx533c";
  FpDevice *dev = NULL;
  gint64 t0;

  for (guint i = 0; i < devices->len; i++)
    {
      FpDevice *d = g_ptr_array_index (devices, i);

      printf ("device: %s (driver %s)\n", fp_device_get_name (d), fp_device_get_driver (d));
      if (!strcmp (fp_device_get_driver (d), want))
        dev = d;
    }
  if (!dev)
    {
      printf ("@ NODEVICE the %s driver did not pick up a device\n", want);
      return 1;
    }
  if (!strcmp (cmd, "serve"))
    return serve (dev);
  t0 = g_get_monotonic_time ();
  if (!fp_device_open_sync (dev, NULL, &error))
    {
      printf ("open failed: %s\n", error->message);
      return 1;
    }
  printf ("open ok in %.0f ms; stages %d, features 0x%x\n", (g_get_monotonic_time () - t0) / 1000.0,
          fp_device_get_nr_enroll_stages (dev), fp_device_get_features (dev));

  if (!strcmp (cmd, "enroll") && argc > 2)
    {
      g_autoptr(FpPrint) tpl = fp_print_new (dev);
      g_autoptr(FpPrint) print = NULL;
      g_autofree guchar *data = NULL;
      gsize len;

      fp_print_set_finger (tpl, FP_FINGER_RIGHT_INDEX);
      printf ("touch the sensor %d times, moving the finger a little each time\n", fp_device_get_nr_enroll_stages (dev));
      print = fp_device_enroll_sync (dev, g_object_ref (tpl), NULL, on_enroll, NULL, &error);
      if (!print)
        printf ("enroll failed: %s\n", error->message);
      else if (fp_print_serialize (print, &data, &len, &error))
        {
          g_file_set_contents_full (argv[2], (char *) data, len, G_FILE_SET_CONTENTS_CONSISTENT, 0600, &error);
          printf ("enrolled, %zu bytes written to %s\n", len, argv[2]);
        }
    }
  else if (!strcmp (cmd, "verify") && argc > 2)
    {
      g_autoptr(FpPrint) print = load_print (argv[2]);
      int n = argc > 3 ? atoi (argv[3]) : 1, ok = 0;

      for (int i = 0; i < n; i++)
        {
          gboolean match = FALSE;

          printf ("verify %d/%d: touch the sensor\n", i + 1, n);
          fflush (stdout);
          g_clear_error (&error);
          t0 = g_get_monotonic_time ();
          if (!fp_device_verify_sync (dev, print, NULL, NULL, NULL, &match, NULL, &error))
            printf ("  %s\n", error->message);
          else
            printf ("  %s\n", match ? "MATCH" : "no match");
          ok += match;
        }
      printf ("%d of %d matched\n", ok, n);
    }
  else if (!strcmp (cmd, "identify") && argc > 2)
    {
      g_autoptr(GPtrArray) gallery = g_ptr_array_new_with_free_func (g_object_unref);
      g_autoptr(FpPrint) match = NULL;

      for (int i = 2; i < argc; i++)
        g_ptr_array_add (gallery, load_print (argv[i]));
      printf ("identify: touch the sensor\n");
      fflush (stdout);
      if (!fp_device_identify_sync (dev, gallery, NULL, NULL, NULL, &match, NULL, &error))
        printf ("  %s\n", error->message);
      else if (match)
        {
          guint idx = 0;

          g_ptr_array_find (gallery, match, &idx);
          printf ("  MATCH: %s\n", argv[2 + idx]);
        }
      else
        printf ("  no match\n");
    }
  else if (!strcmp (cmd, "cancel"))
    {
      g_autoptr(FpPrint) tpl = fp_print_new (dev);
      g_autoptr(FpPrint) print = NULL;
      g_autoptr(GCancellable) cancel = g_cancellable_new ();

      g_timeout_add (1500, cancel_later, cancel);
      t0 = g_get_monotonic_time ();
      print = fp_device_enroll_sync (dev, g_object_ref (tpl), cancel, on_enroll, NULL, &error);
      if (!print)
        printf ("enroll ended after %.0f ms: %s\n", (g_get_monotonic_time () - t0) / 1000.0, error->message);
      else
        printf ("enroll returned a print?\n");
    }
  g_clear_error (&error);
  if (!fp_device_close_sync (dev, NULL, &error))
    printf ("close failed: %s\n", error->message);
  else
    printf ("closed\n");
  return 0;
}
