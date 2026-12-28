/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Copyright (C) 2026 Legolabs srl */
/*
 * Goodix 27c6:533c - libfprint driver module (Ubuntu "touch other drivers"
 * loader: a shared object exporting fpi_tod_shared_driver_get_type).
 *
 * The sensor session (gx_core) is blocking code, so every operation runs in
 * a worker thread and hands its result back to libfprint's main context.
 *
 * Prints are matched on the host. An enrolled print is a map of the finger
 * (gx_alg) carried inside the FpPrint that fprintd stores. After a confident
 * match the map is extended with the new touch and the grown map is kept in
 * this driver's own directory, keyed by an id stored in the print.
 */
#define FP_COMPONENT "gx533c"

#include <drivers_api.h>

#include <errno.h>
#include <glib/gstdio.h>
#include <gmodule.h>
#include <string.h>
#include <unistd.h>

#include "gx_alg.h"
#include "gx_core.h"

#define GX_ENROLL_STAGES 16
#define STATE_MAGIC 0x53355847u   /* "GX5S" */

struct _FpiDeviceGx533c
{
  FpDevice      parent;

  GUsbDevice   *usb;
  GxIo          io;
  GxSensor     *sensor;
  gint          stop;            /* atomic: the current operation must end */
  GThread      *worker;
  GMainContext *ctx;             /* where results are delivered */
  gboolean      claimed;
  char         *state_dir;

  uint16_t      reference[GX_PIXELS];   /* no-finger frame */
  gboolean      have_reference;
  int           phantoms;        /* "touch" events with an empty frame, in a row */
};

G_DECLARE_FINAL_TYPE (FpiDeviceGx533c, fpi_device_gx533c, FPI, DEVICE_GX533C, FpDevice)
G_DEFINE_TYPE (FpiDeviceGx533c, fpi_device_gx533c, FP_TYPE_DEVICE)

/* --------------------------------------------------------------- transport */

static int
io_write (void *ctx, const uint8_t *buf, size_t len, unsigned timeout_ms)
{
  FpiDeviceGx533c *self = ctx;
  gsize done = 0;

  g_autoptr(GError) error = NULL;

  if (!g_usb_device_bulk_transfer (self->usb, 0x01, (guint8 *) buf, len, &done, timeout_ms, NULL, &error))
    {
      fp_dbg ("usb write: %s", error->message);
      return GX_ERR_IO;
    }
  return done == len ? GX_OK : GX_ERR_IO;
}

static int
io_read (void *ctx, uint8_t *buf, size_t max, unsigned timeout_ms)
{
  FpiDeviceGx533c *self = ctx;

  g_autoptr(GError) error = NULL;
  gsize done = 0;
  gboolean ok = g_usb_device_bulk_transfer (self->usb, 0x83, buf, max, &done, timeout_ms, NULL, &error);

  /* On an error the library may leave the count meaningless. */
  if (done > 0 && done <= max)
    return (int) done;
  if (ok || g_error_matches (error, G_USB_DEVICE_ERROR, G_USB_DEVICE_ERROR_TIMED_OUT))
    return GX_ERR_TIMEOUT;
  fp_dbg ("usb read: %s %d %s", g_quark_to_string (error->domain), error->code, error->message);
  return GX_ERR_IO;
}

static int
io_stop (void *ctx)
{
  FpiDeviceGx533c *self = ctx;

  return g_atomic_int_get (&self->stop);
}

/* -------------------------------------------------------------------- state */

static char *
pick_state_dir (void)
{
  const char *env = g_getenv ("GX533C_STATE_DIR");
  g_autofree char *user = g_build_filename (g_get_user_data_dir (), "gx533c", NULL);
  const char *tries[] = { env, "/var/lib/fprint/.gx533c", user };

  for (guint i = 0; i < G_N_ELEMENTS (tries); i++)
    if (tries[i] && g_mkdir_with_parents (tries[i], 0700) == 0 && g_access (tries[i], W_OK) == 0)
      return g_strdup (tries[i]);
  return NULL;
}

static gboolean
write_private (const char *path, const guint8 *data, gsize len)
{
  g_autoptr(GError) error = NULL;

  if (!g_file_set_contents_full (path, (const char *) data, (gssize) len,
                                 G_FILE_SET_CONTENTS_CONSISTENT, 0600, &error))
    {
      fp_warn ("cannot write %s: %s", path, error->message);
      return FALSE;
    }
  return TRUE;
}

/* Idle touch levels and the no-finger frame survive restarts, so a finger
 * resting on the sensor when the service starts does no harm. */
static void
state_save (FpiDeviceGx533c *self)
{
  g_autofree char *path = NULL;
  g_autofree guint8 *buf = NULL;
  gsize len = 4 + sizeof (uint16_t) * (GX_AREAS + GX_PIXELS);
  uint16_t idle[GX_AREAS];
  guint32 magic = STATE_MAGIC;

  if (!self->state_dir || !self->have_reference)
    return;
  gx_sensor_get_idle (self->sensor, idle);
  buf = g_malloc (len);
  memcpy (buf, &magic, 4);
  memcpy (buf + 4, idle, sizeof idle);
  memcpy (buf + 4 + sizeof idle, self->reference, sizeof self->reference);
  path = g_build_filename (self->state_dir, "sensor.bin", NULL);
  write_private (path, buf, len);
}

static gboolean
state_load (FpiDeviceGx533c *self, uint16_t idle[GX_AREAS])
{
  g_autofree char *path = NULL;
  g_autofree char *buf = NULL;
  gsize len = 0;
  guint32 magic;

  if (!self->state_dir)
    return FALSE;
  path = g_build_filename (self->state_dir, "sensor.bin", NULL);
  if (!g_file_get_contents (path, &buf, &len, NULL) ||
      len != 4 + sizeof (uint16_t) * (GX_AREAS + GX_PIXELS))
    return FALSE;
  memcpy (&magic, buf, 4);
  if (magic != STATE_MAGIC)
    return FALSE;
  memcpy (idle, buf + 4, sizeof (uint16_t) * GX_AREAS);
  memcpy (self->reference, buf + 4 + sizeof (uint16_t) * GX_AREAS, sizeof self->reference);
  self->have_reference = TRUE;
  return TRUE;
}

/* ---------------------------------------------------------------- templates */

typedef struct
{
  char       *id;       /* names the learned copy in the state directory */
  GxTemplate *tpl;
  gboolean    dirty;
} Enrolled;

static void
enrolled_free (Enrolled *e)
{
  if (!e)
    return;
  g_free (e->id);
  g_free (e->tpl);
  g_free (e);
}

static gboolean
id_is_sane (const char *id)
{
  gsize n = strlen (id);

  if (n < 8 || n > 64)
    return FALSE;
  for (gsize i = 0; i < n; i++)
    if (!g_ascii_isxdigit (id[i]))
      return FALSE;
  return TRUE;
}

static char *
learned_path (FpiDeviceGx533c *self, const char *id)
{
  g_autofree char *name = g_strconcat (id, ".tpl", NULL);

  return self->state_dir ? g_build_filename (self->state_dir, name, NULL) : NULL;
}

/* The map of a print: the learned copy if there is one, else the enrolled one. */
static Enrolled *
enrolled_from_print (FpiDeviceGx533c *self, FpPrint *print)
{
  g_autoptr(GVariant) data = NULL;
  g_autoptr(GVariant) bytes = NULL;
  g_autofree char *path = NULL;
  g_autofree char *learned = NULL;
  const char *id = NULL;
  const guint8 *raw;
  gsize len = 0, llen = 0;
  Enrolled *e;

  g_object_get (print, "fpi-data", &data, NULL);
  if (!data || !g_variant_check_format_string (data, "(s@ay)", FALSE))
    return NULL;
  g_variant_get (data, "(&s@ay)", &id, &bytes);
  if (!id_is_sane (id))
    return NULL;
  e = g_new0 (Enrolled, 1);
  e->id = g_strdup (id);
  e->tpl = g_malloc (sizeof (GxTemplate));
  path = learned_path (self, id);
  if (path && g_file_get_contents (path, &learned, &llen, NULL) &&
      gx_template_unpack (e->tpl, (const guint8 *) learned, llen) == 0)
    return e;
  raw = g_variant_get_fixed_array (bytes, &len, 1);
  if (gx_template_unpack (e->tpl, raw, len) == 0)
    return e;
  enrolled_free (e);
  return NULL;
}

static void
enrolled_save (FpiDeviceGx533c *self, Enrolled *e)
{
  g_autofree char *path = learned_path (self, e->id);
  g_autofree guint8 *packed = NULL;
  size_t len = 0;

  if (!e->dirty || !path)
    return;
  packed = gx_template_pack (e->tpl, &len);
  if (packed && write_private (path, packed, len))
    e->dirty = FALSE;
}

/* -------------------------------------------------------------- operations */

typedef enum { RES_OK, RES_MATCH, RES_NO_MATCH, RES_RETRY, RES_ERROR, RES_CANCELLED } ResKind;

typedef struct
{
  FpiDeviceGx533c *self;
  FpiDeviceAction  action;
  /* in */
  GPtrArray       *gallery;      /* Enrolled, parallel to prints */
  GPtrArray       *prints;       /* FpPrint */
  /* out */
  ResKind          kind;
  FpDeviceRetry    retry;
  GError          *error;
  int              match;        /* index into gallery */
  guint8          *packed;       /* enrol: the new template */
  gsize            packed_len;
} Op;

static void
op_free (Op *op)
{
  g_clear_pointer (&op->gallery, g_ptr_array_unref);
  g_clear_pointer (&op->prints, g_ptr_array_unref);
  g_clear_error (&op->error);
  g_free (op->packed);
  g_object_unref (op->self);
  g_free (op);
}

static void
post (FpiDeviceGx533c *self, GSourceFunc fn, gpointer data)
{
  GSource *src = g_idle_source_new ();

  g_source_set_priority (src, G_PRIORITY_DEFAULT);
  g_source_set_callback (src, fn, data, NULL);
  g_source_attach (src, self->ctx);
  g_source_unref (src);
}

/* Progress notes from the worker to the main context. */
typedef struct
{
  FpiDeviceGx533c *self;
  gboolean         finger;       /* finger status change */
  gboolean         present;
  int              stage;        /* enrol progress, when !finger */
  GError          *error;
} Note;

static gboolean
note_deliver (gpointer data)
{
  Note *n = data;
  FpDevice *dev = FP_DEVICE (n->self);

  if (n->finger)
    {
      if (n->present)
        fpi_device_report_finger_status_changes (dev, FP_FINGER_STATUS_PRESENT, FP_FINGER_STATUS_NEEDED);
      else
        fpi_device_report_finger_status_changes (dev, FP_FINGER_STATUS_NEEDED, FP_FINGER_STATUS_PRESENT);
    }
  else if (fpi_device_get_current_action (dev) == FPI_DEVICE_ACTION_ENROLL)
    {
      fpi_device_enroll_progress (dev, n->stage, NULL, g_steal_pointer (&n->error));
    }
  g_clear_error (&n->error);
  g_object_unref (n->self);
  g_free (n);
  return G_SOURCE_REMOVE;
}

static void
note_finger (FpiDeviceGx533c *self, gboolean present)
{
  Note *n = g_new0 (Note, 1);

  n->self = g_object_ref (self);
  n->finger = TRUE;
  n->present = present;
  post (self, note_deliver, n);
}

static void
note_enroll (FpiDeviceGx533c *self, int stage, GError *error)
{
  Note *n = g_new0 (Note, 1);

  n->self = g_object_ref (self);
  n->stage = stage;
  n->error = error;
  post (self, note_deliver, n);
}

static void
op_fail (Op *op, int r)
{
  if (r == GX_ERR_CANCELLED || g_atomic_int_get (&op->self->stop))
    {
      op->kind = RES_CANCELLED;
      op->error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "Operation was cancelled");
      return;
    }
  op->kind = RES_ERROR;
  if (r == GX_ERR_UNSUPPORTED)
    op->error = fpi_device_error_new_msg (FP_DEVICE_ERROR_NOT_SUPPORTED, "%s", gx_sensor_error (op->self->sensor));
  else if (r == GX_ERR_IO)
    op->error = fpi_device_error_new_msg (FP_DEVICE_ERROR_PROTO, "USB transfer failed: %s", gx_sensor_error (op->self->sensor));
  else
    op->error = fpi_device_error_new_msg (FP_DEVICE_ERROR_PROTO, "%s",
                                          r == GX_ERR_TIMEOUT ? "The sensor did not answer" : gx_sensor_error (op->self->sensor));
}

static float
raw_cover (const uint16_t *px)
{
  int n = 0;

  for (int i = 0; i < GX_PIXELS; i++)
    n += px[i] < 4090;
  return (float) n / GX_PIXELS;
}

/* Bring the session up: used at open and whenever the sensor stops making
 * sense (after a suspend it has forgotten the secure channel). */
static int
sensor_start (FpiDeviceGx533c *self)
{
  uint16_t idle[GX_AREAS], areas[GX_AREAS], saved[GX_AREAS];
  gboolean have_saved;
  int r;

  if ((r = gx_sensor_open (self->sensor)) != GX_OK)
    return r;
  if ((r = gx_sensor_read_areas (self->sensor, areas)) != GX_OK)
    return r;
  have_saved = state_load (self, saved);
  /* A finger lowers a level and nothing raises it, so of a saved idle level
   * and the one read now, the higher is the better guess; a reading far
   * below the saved one is a finger. */
  for (int i = 0; i < GX_AREAS; i++)
    idle[i] = have_saved ? MAX (saved[i], areas[i]) : areas[i];
  gx_sensor_set_idle (self->sensor, idle);
  if (have_saved && gx_sensor_touched (self->sensor, areas) == 0)
    gx_sensor_set_idle (self->sensor, areas);
  return GX_OK;
}

/* A frame, with one fresh start of the session if the sensor refuses (after
 * a suspend it still answers simple commands but has dropped the channel). */
static int
frame_retry (FpiDeviceGx533c *self, int finger, uint16_t *px)
{
  int r = gx_sensor_frame (self->sensor, finger, px);

  if (r == GX_OK || r == GX_ERR_CANCELLED || g_atomic_int_get (&self->stop))
    return r;
  fp_info ("frame failed (%s), starting over", gx_sensor_error (self->sensor));
  if ((r = sensor_start (self)) != GX_OK)
    return r;
  return gx_sensor_frame (self->sensor, finger, px);
}

/* Before each operation: check the session, follow the idle levels, and
 * refresh the no-finger frame when the sensor is free. */
static int
sensor_prepare (FpiDeviceGx533c *self)
{
  uint16_t areas[GX_AREAS], idle[GX_AREAS], frame[GX_PIXELS];
  gboolean raised = FALSE;
  int r;

  r = gx_sensor_read_areas (self->sensor, areas);
  if (r != GX_OK && r != GX_ERR_CANCELLED)
    {
      fp_info ("sensor session lost (%s), starting over", gx_sensor_error (self->sensor));
      if ((r = sensor_start (self)) != GX_OK)
        return r;
      r = gx_sensor_read_areas (self->sensor, areas);
    }
  if (r != GX_OK)
    return r;
  gx_sensor_get_idle (self->sensor, idle);
  for (int i = 0; i < GX_AREAS; i++)
    if (areas[i] > idle[i])
      {
        idle[i] = areas[i];
        raised = TRUE;
      }
  if (raised)
    gx_sensor_set_idle (self->sensor, idle);
  if (gx_sensor_touched (self->sensor, areas) != 0)
    {
      /* Probably the finger of the previous operation: give it time to go. */
      r = gx_sensor_wait_up (self->sensor, 1500);
      if (r != GX_OK && r != GX_ERR_TIMEOUT)
        return r;
      if ((r = gx_sensor_read_areas (self->sensor, areas)) != GX_OK)
        return r;
    }
  if (gx_sensor_touched (self->sensor, areas) == 0)
    {
      if ((r = frame_retry (self, 0, frame)) != GX_OK)
        return r;
      if ((r = gx_sensor_read_areas (self->sensor, areas)) != GX_OK)
        return r;
      if (gx_sensor_touched (self->sensor, areas) == 0)
        {
          memcpy (self->reference, frame, sizeof frame);
          self->have_reference = TRUE;
          state_save (self);
        }
    }
  return GX_OK;
}

/* Test aid: with GX533C_DUMP_DIR set, every frame that is compared is kept
 * (frame, then reference, as gx_eval reads them) with its score in the name.
 * The system service does not set it. */
static void
dump_frame (FpiDeviceGx533c *self, const uint16_t *frame, float margin, gboolean accepted)
{
  const char *dir = g_getenv ("GX533C_DUMP_DIR");
  g_autofree char *name = NULL;
  g_autofree char *path = NULL;
  g_autofree guint8 *buf = NULL;

  if (!dir || g_mkdir_with_parents (dir, 0700) != 0)
    return;
  name = g_strdup_printf ("%" G_GINT64_FORMAT "-%s-%.2f.u16", g_get_real_time () / 1000,
                          accepted ? "acc" : "rej", margin);
  path = g_build_filename (dir, name, NULL);
  buf = g_malloc (2 * sizeof self->reference);
  memcpy (buf, frame, sizeof self->reference);
  memcpy (buf + sizeof self->reference, self->reference, sizeof self->reference);
  write_private (path, buf, 2 * sizeof self->reference);
}

typedef enum { TOUCH_OK, TOUCH_EMPTY, TOUCH_FAILED } TouchResult;

/* Wait for a finger. On TOUCH_FAILED the op already carries its result. */
static TouchResult
wait_touch (Op *op)
{
  FpiDeviceGx533c *self = op->self;
  int r;

  if (!self->have_reference)
    {
      /* Only on the very first start with a finger resting on the sensor. */
      op->kind = RES_RETRY;
      op->retry = FP_DEVICE_RETRY_REMOVE_FINGER;
      gx_sensor_wait_up (self->sensor, 3000);
      return TOUCH_FAILED;
    }
  r = gx_sensor_wait_down (self->sensor, -1);
  if (r != GX_OK && r != GX_ERR_CANCELLED)
    {
      /* One fresh start, then give up. */
      fp_info ("waiting for a finger failed (%s), starting over", gx_sensor_error (self->sensor));
      if ((r = sensor_start (self)) == GX_OK)
        r = gx_sensor_wait_down (self->sensor, -1);
    }
  if (r != GX_OK)
    {
      op_fail (op, r);
      return TOUCH_FAILED;
    }
  return TOUCH_OK;
}

/* A touch whose frames show no skin: either the finger was already gone, or
 * the idle levels have drifted and there never was one. */
static void
empty_touch (Op *op)
{
  FpiDeviceGx533c *self = op->self;
  uint16_t areas[GX_AREAS] = { 0 };

  if (gx_sensor_read_areas (self->sensor, areas) != GX_OK)
    return;
  if (gx_sensor_touched (self->sensor, areas) == 0)
    {
      self->phantoms = 0;
      return;
    }
  if (++self->phantoms >= 2)
    {
      fp_info ("touch levels drifted, taking the current ones as idle");
      gx_sensor_set_idle (self->sensor, areas);
      self->phantoms = 0;
    }
  else
    {
      g_usleep (100 * 1000);
    }
}

static void
run_verify (Op *op)
{
  FpiDeviceGx533c *self = op->self;
  g_autofree GxView *view = g_malloc (sizeof (GxView));
  uint16_t frame[GX_PIXELS];
  int r;

  if ((r = sensor_prepare (self)) != GX_OK)
    {
      op_fail (op, r);
      return;
    }
  for (;;)
    {
      GxMatch best = { .score = -9 };
      float best_cover = 0;
      int best_idx = -1, usable = 0;

      if (wait_touch (op) != TOUCH_OK)
        return;
      /* Touches are short (150-300 ms): read at once, and keep reading and
       * comparing while the finger is there. */
      for (int k = 0; k < 6; k++)
        {
          float cover;

          if ((r = frame_retry (self, 1, frame)) != GX_OK)
            {
              op_fail (op, r);
              return;
            }
          cover = raw_cover (frame);
          if (cover > best_cover)
            best_cover = cover;
          if (cover < 0.30f)
            {
              if (best_cover >= 0.30f || k >= 2)
                break;          /* the finger has left, or never arrived */
              continue;
            }
          gx_clean (frame, self->reference, view);
          if (view->cover < 0.30f)
            continue;
          usable++;
          {
            float frame_margin = -1;
            gboolean frame_ok = FALSE;

            for (guint i = 0; i < op->gallery->len; i++)
              {
                Enrolled *e = g_ptr_array_index (op->gallery, i);
                GxMatch m;

                gx_match (view, e->tpl, &m);
                if (m.score > -9 && gx_margin (&m) > frame_margin)
                  frame_margin = gx_margin (&m);
                if (m.score > -9 && (best_idx < 0 || gx_margin (&m) > gx_margin (&best)))
                  {
                    best = m;
                    best_idx = (int) i;
                  }
                if (gx_accept (&m))
                  {
                    frame_ok = TRUE;
                    break;
                  }
              }
            dump_frame (self, frame, frame_margin, frame_ok);
          }
          if (best_idx >= 0 && gx_accept (&best))
            break;
        }
      if (best_cover < 0.10f)
        {
          empty_touch (op);
          continue;             /* nothing to tell anybody */
        }
      self->phantoms = 0;
      note_finger (self, TRUE);
      if (best_idx >= 0)
        fp_dbg ("best: print %d map %d ncc %.2f elastic %.2f overlap %.2f margin %.2f",
                best_idx, best.map, best.ncc, best.ncc_el, best.overlap, gx_margin (&best));
      if (best_idx >= 0 && gx_accept (&best))
        {
          Enrolled *e = g_ptr_array_index (op->gallery, best_idx);

          op->kind = RES_MATCH;
          op->match = best_idx;
          /* view still holds the accepted frame */
          if (gx_template_learn (e->tpl, view, &best) >= GX_PIXELS / 50)
            {
              e->dirty = TRUE;
              enrolled_save (self, e);
            }
          return;
        }
      if (!usable)
        {
          op->kind = RES_RETRY;
          op->retry = best_cover < 0.30f ? FP_DEVICE_RETRY_TOO_SHORT : FP_DEVICE_RETRY_CENTER_FINGER;
        }
      else
        {
          op->kind = RES_NO_MATCH;
        }
      gx_sensor_wait_up (self->sensor, 2000);
      return;
    }
}

static void
run_enroll (Op *op)
{
  FpiDeviceGx533c *self = op->self;
  g_autofree GxView *view = g_malloc (sizeof (GxView));
  GxEnroll *enroll = gx_enroll_new ();
  uint16_t frame[GX_PIXELS], best_frame[GX_PIXELS];
  int stage = 0, same = 0, r;
  size_t len = 0;
  double area = 0;

  if ((r = sensor_prepare (self)) != GX_OK)
    {
      op_fail (op, r);
      goto out;
    }
  while (stage < GX_ENROLL_STAGES)
    {
      float best_cover = 0;

      if (wait_touch (op) != TOUCH_OK)
        goto out;
      for (int k = 0; k < 3; k++)
        {
          float cover;

          if ((r = frame_retry (self, 1, frame)) != GX_OK)
            {
              op_fail (op, r);
              goto out;
            }
          cover = raw_cover (frame);
          if (cover >= best_cover)   /* of equals, the later one has settled more */
            {
              best_cover = cover;
              memcpy (best_frame, frame, sizeof frame);
            }
        }
      if (best_cover < 0.10f)
        {
          empty_touch (op);
          continue;
        }
      self->phantoms = 0;
      note_finger (self, TRUE);
      gx_clean (best_frame, self->reference, view);
      switch (gx_enroll_add (enroll, view))
        {
        case GX_ENROLL_ADDED:
        case GX_ENROLL_NEW_PATCH:
          note_enroll (self, ++stage, NULL);
          break;

        case GX_ENROLL_SAME:
          /* The same spot again teaches little: count every second one. */
          if (++same % 2 == 0)
            note_enroll (self, ++stage, NULL);
          else
            note_enroll (self, stage, fpi_device_retry_new_msg (FP_DEVICE_RETRY_GENERAL,
                                                                "Move your finger a little between touches"));
          break;

        default:
          note_enroll (self, stage, fpi_device_retry_new (best_cover < 0.30f ? FP_DEVICE_RETRY_TOO_SHORT :
                                                          FP_DEVICE_RETRY_CENTER_FINGER));
          break;
        }
      if (stage < GX_ENROLL_STAGES)
        {
          r = gx_sensor_wait_up (self->sensor, 10000);
          if (r != GX_OK && r != GX_ERR_TIMEOUT)
            {
              op_fail (op, r);
              goto out;
            }
          note_finger (self, FALSE);
        }
    }
  gx_enroll_finish (enroll);
  for (int i = 0; i < enroll->tpl.n_maps; i++)
    area += (double) enroll->tpl.maps[i].area / GX_PIXELS;
  fp_dbg ("enrolled: %d maps, %.1f frames of skin", enroll->tpl.n_maps, area);
  op->packed = gx_template_pack (&enroll->tpl, &len);
  op->packed_len = len;
  if (!op->packed || area < 1.5)
    {
      op->kind = RES_ERROR;
      op->error = fpi_device_error_new_msg (FP_DEVICE_ERROR_GENERAL, "Too little of the finger was seen, please try again");
    }
  else
    {
      op->kind = RES_OK;
    }
out:
  gx_enroll_free (enroll);
}

static void
run_open (Op *op)
{
  FpiDeviceGx533c *self = op->self;
  int r = sensor_start (self);

  if (r != GX_OK)
    {
      op_fail (op, r);
      return;
    }
  fp_info ("sensor ready, firmware %s", gx_sensor_firmware (self->sensor));
  r = sensor_prepare (self);
  if (r != GX_OK)
    op_fail (op, r);
}

static gboolean
op_done (gpointer data)
{
  Op *op = data;
  FpiDeviceGx533c *self = op->self;
  FpDevice *dev = FP_DEVICE (self);
  GError *error = g_steal_pointer (&op->error);

  g_thread_join (g_steal_pointer (&self->worker));
  switch (op->action)
    {
    case FPI_DEVICE_ACTION_OPEN:
      if (error)
        {
          g_clear_pointer (&self->sensor, gx_sensor_free);
          g_usb_device_release_interface (self->usb, 0, 0, NULL);
          self->claimed = FALSE;
        }
      fpi_device_open_complete (dev, error);
      break;

    case FPI_DEVICE_ACTION_CLOSE:
      {
        g_autoptr(GError) release_error = NULL;

        g_clear_pointer (&self->sensor, gx_sensor_free);
        if (self->claimed)
          g_usb_device_release_interface (self->usb, 0, 0, &release_error);
        self->claimed = FALSE;
        fpi_device_close_complete (dev, g_steal_pointer (&release_error));
      }
      break;

    case FPI_DEVICE_ACTION_ENROLL:
      if (op->kind == RES_OK)
        {
          FpPrint *print = NULL;
          g_autofree char *id = g_strdup_printf ("%08x%08x%08x%08x", g_random_int (), g_random_int (),
                                                 g_random_int (), g_random_int ());
          GVariant *bytes = g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE, op->packed, op->packed_len, 1);

          fpi_device_get_enroll_data (dev, &print);
          fpi_print_set_type (print, FPI_PRINT_RAW);
          g_object_set (print, "fpi-data", g_variant_new ("(s@ay)", id, bytes), NULL);
          fpi_device_enroll_complete (dev, g_object_ref (print), NULL);
        }
      else
        {
          if (!error)
            error = fpi_device_error_new (FP_DEVICE_ERROR_GENERAL);
          fpi_device_enroll_complete (dev, NULL, error);
        }
      break;

    case FPI_DEVICE_ACTION_VERIFY:
      if (op->kind == RES_MATCH)
        fpi_device_verify_report (dev, FPI_MATCH_SUCCESS, NULL, NULL);
      else if (op->kind == RES_NO_MATCH)
        fpi_device_verify_report (dev, FPI_MATCH_FAIL, NULL, NULL);
      else if (op->kind == RES_RETRY)
        fpi_device_verify_report (dev, FPI_MATCH_ERROR, NULL, fpi_device_retry_new (op->retry));
      fpi_device_verify_complete (dev, error);
      break;

    case FPI_DEVICE_ACTION_IDENTIFY:
      if (op->kind == RES_MATCH)
        fpi_device_identify_report (dev, g_ptr_array_index (op->prints, op->match), NULL, NULL);
      else if (op->kind == RES_NO_MATCH)
        fpi_device_identify_report (dev, NULL, NULL, NULL);
      else if (op->kind == RES_RETRY)
        fpi_device_identify_report (dev, NULL, NULL, fpi_device_retry_new (op->retry));
      fpi_device_identify_complete (dev, error);
      break;

    case FPI_DEVICE_ACTION_NONE:
    case FPI_DEVICE_ACTION_PROBE:
    case FPI_DEVICE_ACTION_CAPTURE:
    case FPI_DEVICE_ACTION_LIST:
    case FPI_DEVICE_ACTION_DELETE:
    case FPI_DEVICE_ACTION_CLEAR_STORAGE:
    default:
      g_clear_error (&error);
      break;
    }
  op_free (op);
  return G_SOURCE_REMOVE;
}

static gpointer
op_thread (gpointer data)
{
  Op *op = data;
  FpiDeviceGx533c *self = op->self;

  switch (op->action)
    {
    case FPI_DEVICE_ACTION_OPEN:
      run_open (op);
      break;

    case FPI_DEVICE_ACTION_CLOSE:
      gx_sensor_sleep (self->sensor);
      break;

    case FPI_DEVICE_ACTION_ENROLL:
      run_enroll (op);
      break;

    case FPI_DEVICE_ACTION_VERIFY:
    case FPI_DEVICE_ACTION_IDENTIFY:
      run_verify (op);
      break;

    case FPI_DEVICE_ACTION_NONE:
    case FPI_DEVICE_ACTION_PROBE:
    case FPI_DEVICE_ACTION_CAPTURE:
    case FPI_DEVICE_ACTION_LIST:
    case FPI_DEVICE_ACTION_DELETE:
    case FPI_DEVICE_ACTION_CLEAR_STORAGE:
    default:
      break;
    }
  post (self, op_done, op);
  return NULL;
}

static Op *
op_new (FpiDeviceGx533c *self, FpiDeviceAction action)
{
  Op *op = g_new0 (Op, 1);

  op->self = g_object_ref (self);
  op->action = action;
  op->match = -1;
  g_clear_pointer (&self->ctx, g_main_context_unref);
  self->ctx = g_main_context_ref_thread_default ();
  g_atomic_int_set (&self->stop, 0);
  return op;
}

static void
op_start (Op *op)
{
  op->self->worker = g_thread_new ("gx533c", op_thread, op);
}

/* ------------------------------------------------------------ device class */

static void
gx_open (FpDevice *dev)
{
  FpiDeviceGx533c *self = FPI_DEVICE_GX533C (dev);
  GError *error = NULL;

  self->usb = fpi_device_get_usb_device (dev);
  if (!g_usb_device_claim_interface (self->usb, 0, 0, &error))
    {
      fpi_device_open_complete (dev, error);
      return;
    }
  self->claimed = TRUE;
  if (!self->state_dir)
    self->state_dir = pick_state_dir ();
  self->io = (GxIo){ .ctx = self, .write = io_write, .read = io_read, .stop = io_stop };
  self->sensor = gx_sensor_new (&self->io);
  op_start (op_new (self, FPI_DEVICE_ACTION_OPEN));
}

static void
gx_close (FpDevice *dev)
{
  op_start (op_new (FPI_DEVICE_GX533C (dev), FPI_DEVICE_ACTION_CLOSE));
}

static void
gx_enroll (FpDevice *dev)
{
  fpi_device_report_finger_status_changes (dev, FP_FINGER_STATUS_NEEDED, FP_FINGER_STATUS_NONE);
  op_start (op_new (FPI_DEVICE_GX533C (dev), FPI_DEVICE_ACTION_ENROLL));
}

static void
gx_verify_identify (FpDevice *dev)
{
  FpiDeviceGx533c *self = FPI_DEVICE_GX533C (dev);
  FpiDeviceAction action = fpi_device_get_current_action (dev);
  Op *op = op_new (self, action);

  op->gallery = g_ptr_array_new_with_free_func ((GDestroyNotify) enrolled_free);
  op->prints = g_ptr_array_new_with_free_func (g_object_unref);
  if (action == FPI_DEVICE_ACTION_VERIFY)
    {
      FpPrint *print = NULL;
      Enrolled *e;

      fpi_device_get_verify_data (dev, &print);
      e = enrolled_from_print (self, print);
      if (!e)
        {
          op_free (op);
          fpi_device_verify_complete (dev, fpi_device_error_new_msg (FP_DEVICE_ERROR_DATA_INVALID,
                                                                     "This print was not made by this driver"));
          return;
        }
      g_ptr_array_add (op->gallery, e);
      g_ptr_array_add (op->prints, g_object_ref (print));
    }
  else
    {
      GPtrArray *prints = NULL;

      fpi_device_get_identify_data (dev, &prints);
      for (guint i = 0; prints && i < prints->len; i++)
        {
          FpPrint *print = g_ptr_array_index (prints, i);
          Enrolled *e = enrolled_from_print (self, print);

          if (!e)
            continue;
          g_ptr_array_add (op->gallery, e);
          g_ptr_array_add (op->prints, g_object_ref (print));
        }
    }
  fpi_device_report_finger_status_changes (dev, FP_FINGER_STATUS_NEEDED, FP_FINGER_STATUS_NONE);
  op_start (op);
}

static void
gx_cancel (FpDevice *dev)
{
  FpiDeviceGx533c *self = FPI_DEVICE_GX533C (dev);

  g_atomic_int_set (&self->stop, 1);
}

static void
fpi_device_gx533c_finalize (GObject *object)
{
  FpiDeviceGx533c *self = FPI_DEVICE_GX533C (object);

  g_clear_pointer (&self->sensor, gx_sensor_free);
  g_clear_pointer (&self->ctx, g_main_context_unref);
  g_free (self->state_dir);
  G_OBJECT_CLASS (fpi_device_gx533c_parent_class)->finalize (object);
}

static void
fpi_device_gx533c_init (FpiDeviceGx533c *self)
{
}

static const FpIdEntry id_table[] = {
  { .vid = 0x27c6, .pid = 0x533c },
  { .vid = 0, .pid = 0 },
};

static void
fpi_device_gx533c_class_init (FpiDeviceGx533cClass *klass)
{
  FpDeviceClass *dev_class = FP_DEVICE_CLASS (klass);

  G_OBJECT_CLASS (klass)->finalize = fpi_device_gx533c_finalize;

  dev_class->id = "gx533c";
  dev_class->full_name = "Goodix 533c fingerprint sensor (open driver)";
  dev_class->type = FP_DEVICE_TYPE_USB;
  dev_class->id_table = id_table;
  dev_class->scan_type = FP_SCAN_TYPE_PRESS;
  dev_class->nr_enroll_stages = GX_ENROLL_STAGES;
  dev_class->temp_hot_seconds = -1;   /* waiting for a finger draws next to nothing */

  dev_class->open = gx_open;
  dev_class->close = gx_close;
  dev_class->enroll = gx_enroll;
  dev_class->verify = gx_verify_identify;
  dev_class->identify = gx_verify_identify;
  dev_class->cancel = gx_cancel;

  fpi_device_class_auto_initialize_features (dev_class);
}

/* What the loader looks for. */
G_MODULE_EXPORT GType fpi_tod_shared_driver_get_type (void);

GType
fpi_tod_shared_driver_get_type (void)
{
  return fpi_device_gx533c_get_type ();
}
