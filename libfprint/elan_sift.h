/*
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * Copyright (C) 2026 elan-fingerprint contributors
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 */

/*
 * elan_sift: small self-contained SIFT-style local-feature extractor/matcher
 * for low-resolution fingerprint strips (no external dependencies).
 *
 * The scale of a fingerprint sensor is fixed, so unlike full SIFT this only
 * needs a handful of Gaussian scales around the ridge period; rotation and
 * translation are the only unknowns, handled by the matcher.
 */
#pragma once

#include <glib.h>

G_BEGIN_DECLS

#define ELAN_SIFT_DESC_LEN 128

typedef struct
{
  float x, y;       /* position in the strip image (pixels)      */
  float scale;      /* gaussian sigma of the detection           */
  float ori;        /* dominant orientation (radians)            */
} ElanSiftKp;

typedef struct
{
  int         n;
  ElanSiftKp *kp;
  guint8     *desc;   /* n * ELAN_SIFT_DESC_LEN */
} ElanSift;

typedef struct
{
  float dist_ratio;     /* Lowe ratio test, e.g. 0.85                    */
  float pos_tol;        /* inlier position tolerance in px, e.g. 3.0     */
  float ang_tol;        /* inlier orientation tolerance in rad           */
  float max_rot;        /* reject rotations larger than this (rad)       */
  int   max_matches;    /* cap on candidate correspondences              */
} ElanSiftParams;

void      elan_sift_params_default (ElanSiftParams *p);

/* img: 8-bit grayscale (w*h); pixels equal to 255 are treated as "no data". */
ElanSift *elan_sift_extract (const guint8 *img,
                             int           w,
                             int           h);
void      elan_sift_free (ElanSift *s);

/* Number of geometrically consistent keypoint matches between a and b. */
int       elan_sift_match (const ElanSift       *a,
                           const ElanSift       *b,
                           const ElanSiftParams *p);

/* (De)serialisation for storage inside an FpPrint. */
GBytes   *elan_sift_serialize (const ElanSift *s);
ElanSift *elan_sift_deserialize (const guint8 *data,
                                 gsize         len);

G_END_DECLS
