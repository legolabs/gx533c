/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Copyright (C) 2026 Legolabs srl */
/*
 * Goodix 27c6:533c - image clean-up and fingerprint matching.
 *
 * The sensor sees 5.4 x 4.4 mm of skin, about ten ridges. One such view
 * overlaps a new touch only partly, and a small overlap of nearly parallel
 * ridges is not distinctive, so enrolment stitches its touches into a larger
 * map of the finger and a new touch is compared against the map over as much
 * of its area as possible. Successful, confident matches paint the parts of
 * the touch the map did not have yet, so the map grows to cover where the
 * finger really lands in daily use.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "gx_core.h"

#define GX_MAP 256            /* side of a map, in sensor pixels (12.8 mm) */
#define GX_MAX_MAPS 3         /* separate patches of skin kept per finger */

/* A cleaned touch: ridges around zero, valid where mask is set. */
typedef struct
{
  float   img[GX_PIXELS];
  uint8_t mask[GX_PIXELS];
  int     area;        /* usable pixels */
  float   cover;       /* area / GX_PIXELS */
  float   contrast;    /* median ridge amplitude before normalisation */
} GxView;

/* Raw finger frame + no-finger reference frame -> view. */
void gx_clean (const uint16_t *frame,
               const uint16_t *reference,
               GxView         *out);

typedef struct
{
  float   img[GX_MAP * GX_MAP];
  uint8_t mask[GX_MAP * GX_MAP];
  int     area;
} GxMap;

typedef struct
{
  int   n_maps;
  GxMap maps[GX_MAX_MAPS];
} GxTemplate;

typedef struct
{
  float score;     /* what the search maximised; -9 when nothing was found */
  float ncc;       /* normalised correlation over the overlap */
  float ncc_el;    /* the same after letting tiles of the touch slide a little (skin stretch) */
  float overlap;   /* overlap / area of a whole frame */
  float angle, tx, ty; /* placement of the touch on the map */
  int   map;       /* which map of the template */
} GxMatch;

/* A map prepared for searching (holds its spectra). */
typedef struct _GxTarget GxTarget;
GxTarget *gx_target_new (const GxMap *map);
void      gx_target_free (GxTarget *t);

/* Best placement of a view on one map. */
void gx_match_map (const GxView   *v,
                   const GxTarget *t,
                   float           min_overlap,
                   float           power,
                   GxMatch        *out);
/* Best placement over all maps of a template (builds targets as needed). */
void gx_match (const GxView     *v,
               const GxTemplate *tpl,
               GxMatch          *out);
/* ncc_el minus what an unrelated finger reaches at that overlap. */
float gx_margin (const GxMatch *m);
/* Is this placement good enough to call it the same finger? */
int  gx_accept (const GxMatch *m);
/* Is it good enough to also learn from? */
int  gx_confident (const GxMatch *m);
/* Paint the view onto the map where the map is empty. Returns pixels added. */
int  gx_map_add (GxMap        *map,
                 const GxView *v,
                 float         angle,
                 float         tx,
                 float         ty);

/* Enrolment: feed touches one at a time, then finish. A touch that does not
 * connect to the map yet is kept aside and retried as the map grows. */
enum {
  GX_ENROLL_ADDED,     /* extended a map */
  GX_ENROLL_SAME,      /* fitted, but brought almost nothing new */
  GX_ENROLL_NEW_PATCH, /* does not connect to the map yet: kept aside */
  GX_ENROLL_POOR,      /* not usable (too little contact) */
};
#define GX_MAX_PENDING 24

typedef struct
{
  GxTemplate tpl;
  GxView    *pending[GX_MAX_PENDING];
  int        n_pending;
} GxEnroll;

GxEnroll *gx_enroll_new (void);
void      gx_enroll_free (GxEnroll *e);
int       gx_enroll_add (GxEnroll     *e,
                         const GxView *v);
void      gx_enroll_finish (GxEnroll *e);
void      gx_template_init (GxTemplate *tpl);
/* After a confident match: extend the matched map. Returns pixels added. */
int  gx_template_learn (GxTemplate    *tpl,
                        const GxView  *v,
                        const GxMatch *m);

/* Serialisation: returns malloc'd bytes, or NULL. */
uint8_t *gx_template_pack (const GxTemplate *tpl,
                           size_t           *len);
int      gx_template_unpack (GxTemplate    *tpl,
                             const uint8_t *data,
                             size_t         len);
