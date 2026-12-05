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
 * ELAN swipe sensor stitching helpers.
 *
 * Kept in a header so that the driver (elan.c) and the offline replay/eval
 * tool (tools/elan_replay.c) run exactly the same code.
 */
#pragma once

#include <math.h>
#include <string.h>
#include <stdlib.h>
#include "fpi-assembling.h"

struct elan_stitch_cfg
{
  int frame_width;
  int frame_height;
};

static unsigned char
elan_stitch_get_pixel (struct fpi_frame_asmbl_ctx *ctx,
                       struct fpi_frame           *frame,
                       unsigned int                x,
                       unsigned int                y)
{
  return frame->data[x + y * ctx->frame_width];
}

static int
elan_stitch_cmp_short (const void *a, const void *b)
{
  return (int) *(const unsigned short *) a - (int) *(const unsigned short *) b;
}

/* Existing driver behaviour (elan_process_frame_thirds), for reference. */
static struct fpi_frame *
elan_stitch_process_thirds (const unsigned short *raw_frame, int fw, int fh)
{
  unsigned int frame_size = fw * fh;
  struct fpi_frame *frame = g_malloc (frame_size + sizeof (struct fpi_frame));
  unsigned short *sorted = g_malloc (frame_size * sizeof (short));
  unsigned short lvl0, lvl1, lvl2, lvl3;

  memcpy (sorted, raw_frame, frame_size * sizeof (short));
  qsort (sorted, frame_size, sizeof (short), elan_stitch_cmp_short);
  lvl0 = sorted[0];
  lvl1 = sorted[frame_size * 3 / 10];
  lvl2 = sorted[frame_size * 65 / 100];
  lvl3 = sorted[frame_size - 1];
  g_free (sorted);

  for (unsigned int i = 0; i < frame_size; i++)
    {
      unsigned short px = raw_frame[i];

      if (lvl0 <= px && px < lvl1)
        px = (px - lvl0) * 99 / (lvl1 - lvl0);
      else if (lvl1 <= px && px < lvl2)
        px = 99 + ((px - lvl1) * 56 / (lvl2 - lvl1));
      else
        px = 155 + ((px - lvl2) * 100 / (lvl3 - lvl2));
      frame->data[i] = (unsigned char) px;
    }
  return frame;
}

static FpImage *
elan_stitch_baseline (const struct elan_stitch_cfg *cfg,
                      unsigned short              **raw,
                      unsigned int                  n)
{
  struct fpi_frame_asmbl_ctx ctx = {
    .frame_width = cfg->frame_width,
    .frame_height = cfg->frame_height,
    .image_width = cfg->frame_width * 3 / 2,
    .get_pixel = elan_stitch_get_pixel,
  };
  GSList *frames = NULL;
  FpImage *img;

  /* The driver keeps raw frames newest-first, then process_frame prepends
   * each into a new list, so the stitcher sees them OLDEST-first. Mirror that
   * (raw[] is chronological; prepend while walking backwards). */
  for (int i = (int) n - 1; i >= 0; i--)
    frames = g_slist_prepend (frames,
                              elan_stitch_process_thirds (raw[i], cfg->frame_width, cfg->frame_height));
  fpi_do_movement_estimation (&ctx, frames);
  img = fpi_assemble_frames (&ctx, frames);
  if (img)
    img->flags |= FPI_IMAGE_PARTIAL;
  g_slist_free_full (frames, g_free);
  return img;
}


/* ------------------------------------------------------------------------
 * New stitcher: ZNCC registration on high-passed frames + averaged blending.
 * ---------------------------------------------------------------------- */

#define ELAN_ST_DX_RANGE   12     /* max horizontal shift between frames */
#ifndef ELAN_ST_ERODE
#define ELAN_ST_ERODE      5      /* px eroded from finger boundary       */
#endif
#define ELAN_ST_MIN_OVERLAP 600   /* min valid overlapping pixels         */
#define ELAN_ST_MIN_CORR   0.30f  /* accept registration above this       */

struct elan_st_frame
{
  float         *hp;     /* high-passed (ridge) signal            */
  unsigned char *mask;   /* 1 where finger is present             */
  int            ok;     /* frame usable (enough finger coverage) */
  int            px, py; /* position in canvas coords (set later) */
};

static void
elan_st_boxblur (const float *in, float *out, int w, int h, int r)
{
  float *tmp = g_malloc (w * h * sizeof (float));

  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++)
      {
        float s = 0;
        int n = 0;

        for (int k = -r; k <= r; k++)
          if (x + k >= 0 && x + k < w)
            {
              s += in[y * w + x + k];
              n++;
            }
        tmp[y * w + x] = s / n;
      }
  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++)
      {
        float s = 0;
        int n = 0;

        for (int k = -r; k <= r; k++)
          if (y + k >= 0 && y + k < h)
            {
              s += tmp[(y + k) * w + x];
              n++;
            }
        out[y * w + x] = s / n;
      }
  g_free (tmp);
}

static int
elan_st_cmp_float (const void *a, const void *b)
{
  float x = *(const float *) a, y = *(const float *) b;

  return (x > y) - (x < y);
}

static void
elan_st_prepare (struct elan_st_frame *f, const unsigned short *raw, int w, int h)
{
  int n = w * h;
  float *src = g_malloc (n * sizeof (float));
  float *blur = g_malloc (n * sizeof (float));
  float *sorted = g_malloc (n * sizeof (float));
  float p95;
  int covered = 0;

  for (int i = 0; i < n; i++)
    src[i] = raw[i];
  memcpy (sorted, src, n * sizeof (float));
  qsort (sorted, n, sizeof (float), elan_st_cmp_float);
  p95 = sorted[n * 95 / 100];

  /* ridge signal: remove slowly varying illumination */
  elan_st_boxblur (src, blur, w, h, 4);
  f->hp = g_malloc (n * sizeof (float));
  f->mask = g_malloc (n);
  for (int i = 0; i < n; i++)
    {
      f->hp[i] = src[i] - blur[i];
      f->mask[i] = blur[i] > 0.55f * p95 && p95 > 200.f;
      covered += f->mask[i];
    }
  /* erode: the finger boundary produces high-pass artifacts, ignore a band */
  {
    int er = ELAN_ST_ERODE;
    unsigned char *tmp = g_malloc (n);

    for (int y = 0; y < h; y++)
      for (int x = 0; x < w; x++)
        {
          unsigned char v = 1;

          for (int k = -er; k <= er && v; k++)
            if (x + k < 0 || x + k >= w || !f->mask[y * w + x + k])
              v = 0;
          tmp[y * w + x] = v;
        }
    covered = 0;
    for (int y = 0; y < h; y++)
      for (int x = 0; x < w; x++)
        {
          unsigned char v = 1;

          for (int k = -er; k <= er && v; k++)
            if (y + k < 0 || y + k >= h || !tmp[(y + k) * w + x])
              v = 0;
          f->mask[y * w + x] = v;
          covered += v;
        }
    g_free (tmp);
  }
  f->ok = covered > n * 25 / 100;
  g_free (src);
  g_free (blur);
  g_free (sorted);
}

/* Best (dx,dy) with b(x,y) ~ a(x+dx, y+dy). dy range [dylo,dyhi]. */
#ifndef ELAN_ST_DX_PRIOR
#define ELAN_ST_DX_PRIOR 0.006f   /* correlation penalty per px of dx change */
#endif

static float
elan_st_register (const struct elan_st_frame *a, const struct elan_st_frame *b,
                  int w, int h, int dylo, int dyhi, int prev_dx, int *odx, int *ody)
{
  float best = -2.f;
  float bestc = -2.f;

  *odx = 0;
  *ody = 0;
  for (int dy = dylo; dy <= dyhi; dy++)
    for (int dx = -ELAN_ST_DX_RANGE; dx <= ELAN_ST_DX_RANGE; dx++)
      {
        int ax0 = dx > 0 ? dx : 0, ax1 = dx > 0 ? w : w + dx;
        int ay0 = dy > 0 ? dy : 0, ay1 = dy > 0 ? h : h + dy;
        double n = 0, sa = 0, sb = 0, saa = 0, sbb = 0, sab = 0;

        if ((ax1 - ax0) * (ay1 - ay0) < ELAN_ST_MIN_OVERLAP)
          continue;
        for (int y = ay0; y < ay1; y++)
          {
            const float *pa = a->hp + y * w;
            const float *pb = b->hp + (y - dy) * w - dx;
            const unsigned char *ma = a->mask + y * w;
            const unsigned char *mb = b->mask + (y - dy) * w - dx;

            for (int x = ax0; x < ax1; x++)
              if (ma[x] && mb[x])
                {
                  double va = pa[x], vb = pb[x];

                  n += 1;
                  sa += va;
                  sb += vb;
                  saa += va * va;
                  sbb += vb * vb;
                  sab += va * vb;
                }
          }
        if (n < ELAN_ST_MIN_OVERLAP)
          continue;
        double da = n * saa - sa * sa, db = n * sbb - sb * sb;

        if (da < 1e-6 || db < 1e-6)
          continue;
        float c = (n * sab - sa * sb) / sqrt (da * db);
        float obj = c - ELAN_ST_DX_PRIOR * abs (dx - prev_dx);

        if (obj > best)
          {
            best = obj;
            bestc = c;
            *odx = dx;
            *ody = dy;
          }
      }
  (void) best;
  return bestc;
}

static FpImage *
elan_stitch_new (const struct elan_stitch_cfg *cfg,
                 unsigned short              **raw,
                 unsigned int                  n,
                 gboolean                      invert,
                 int                           smooth)
{
  int w = cfg->frame_width, h = cfg->frame_height;
  struct elan_st_frame *fr = g_new0 (struct elan_st_frame, n);
  int dymax = h - 10;
  int dir = 0;      /* +1 / -1 majority swipe direction */
  int vote = 0;
  int ref = -1;
  FpImage *img = NULL;

  for (unsigned int i = 0; i < n; i++)
    elan_st_prepare (&fr[i], raw[i], w, h);

  /* Pass 1: find the swipe direction by voting on confident, clearly moving
   * pairs of consecutive usable frames. */
  for (unsigned int i = 1; i < n; i++)
    {
      int dx, dy;

      if (!fr[i].ok || !fr[i - 1].ok)
        continue;
      if (elan_st_register (&fr[i - 1], &fr[i], w, h, -dymax, dymax, 0, &dx, &dy) > 0.6f && abs (dy) >= 2)
        vote += dy > 0 ? 1 : -1;
    }
  dir = vote >= 0 ? 1 : -1;

  /* Pass 2: register every usable frame against the last accepted one,
   * constrained to the swipe direction (dy == 0 allowed: duplicate frames). */
  int minx = 0, maxx = 0, miny = 0, maxy = 0, used = 0, prev_dx = 0;

  for (unsigned int i = 0; i < n; i++)
    {
      int dx = 0, dy = 0;

      if (!fr[i].ok)
        continue;
      if (ref < 0)
        {
          fr[i].px = fr[i].py = 0;
          ref = i;
          used++;
          continue;
        }
      float c = elan_st_register (&fr[ref], &fr[i], w, h,
                                  dir > 0 ? 0 : -dymax, dir > 0 ? dymax : 0, prev_dx, &dx, &dy);

      if (c < ELAN_ST_MIN_CORR)
        {
          fr[i].ok = 0;       /* cannot place it reliably: drop */
          continue;
        }
      fr[i].px = fr[ref].px + dx;
      fr[i].py = fr[ref].py + dy;
      if (dy != 0 || dx != 0)
        prev_dx = dx;
      ref = i;
      used++;
      minx = MIN (minx, fr[i].px);
      maxx = MAX (maxx, fr[i].px);
      miny = MIN (miny, fr[i].py);
      maxy = MAX (maxy, fr[i].py);
    }

  if (used >= 2)
    {
      int cw = maxx - minx + w, ch = maxy - miny + h;
      float *sum = g_new0 (float, cw * ch);
      float *cnt = g_new0 (float, cw * ch);

      for (unsigned int i = 0; i < n; i++)
        {
          if (!fr[i].ok)
            continue;
          for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
              {
                int cx = fr[i].px - minx + x, cy = fr[i].py - miny + y;

                if (!fr[i].mask[y * w + x])
                  continue;
                sum[cy * cw + cx] += fr[i].hp[y * w + x];
                cnt[cy * cw + cx] += 1.f;
              }
        }

      for (int i = 0; i < cw * ch; i++)
        if (cnt[i] > 0)
          sum[i] /= cnt[i];

      /* optional denoise: normalized (mask-aware) box blur, `smooth` passes of r=1 */
      for (int pass = 0; pass < smooth; pass++)
        {
          float *ns = g_new0 (float, cw * ch);

          for (int y = 0; y < ch; y++)
            for (int x = 0; x < cw; x++)
              {
                float a = 0, c = 0;

                if (cnt[y * cw + x] <= 0)
                  continue;
                for (int yy = MAX (0, y - 1); yy <= MIN (ch - 1, y + 1); yy++)
                  for (int xx = MAX (0, x - 1); xx <= MIN (cw - 1, x + 1); xx++)
                    if (cnt[yy * cw + xx] > 0)
                      {
                        a += sum[yy * cw + xx];
                        c += 1;
                      }
                ns[y * cw + x] = a / c;
              }
          memcpy (sum, ns, cw * ch * sizeof (float));
          g_free (ns);
        }

      double m = 0, m2 = 0;
      long k = 0;

      for (int i = 0; i < cw * ch; i++)
        if (cnt[i] > 0)
          {
            m += sum[i];
            m2 += sum[i] * sum[i];
            k++;
          }
      double mean = k ? m / k : 0, sd = k ? sqrt (m2 / k - mean * mean) : 1;

      if (sd < 1e-3)
        sd = 1;

      img = fp_image_new (cw, ch);
      img->width = cw;
      img->height = ch;
      img->flags = FPI_IMAGE_PARTIAL;
      for (int i = 0; i < cw * ch; i++)
        {
          if (cnt[i] <= 0)
            {
              img->data[i] = 255;       /* background */
              continue;
            }
          double v = (sum[i] - mean) / (2.5 * sd);   /* ~[-1,1] */
          if (invert)
            v = -v;
          /* ridge-dark-on-light output: high raw signal -> dark? choose via invert */
          int px = (int) (128 - 127 * v);
          img->data[i] = px < 0 ? 0 : (px > 254 ? 254 : px);
        }
      g_free (sum);
      g_free (cnt);
    }

  for (unsigned int i = 0; i < n; i++)
    {
      g_free (fr[i].hp);
      g_free (fr[i].mask);
    }
  g_free (fr);
  return img;
}

G_GNUC_UNUSED static FpImage *
elan_stitch_run (const struct elan_stitch_cfg *cfg,
                 unsigned short              **raw,
                 unsigned int                  n,
                 const char                   *algo)
{
  FpImage *img;

  if (algo && g_str_has_prefix (algo, "new"))
    {
      const char *sm = strstr (algo, "sm");

      img = elan_stitch_new (cfg, raw, n, strstr (algo, "inv") != NULL,
                             sm ? atoi (sm + 2) : 0);
      if (img && strstr (algo, "nopartial"))
        img->flags &= ~FPI_IMAGE_PARTIAL;
      return img;
    }
  img = elan_stitch_baseline (cfg, raw, n);

  if (img && algo && strstr (algo, "noinv"))
    img->flags &= ~FPI_IMAGE_COLORS_INVERTED;
  return img;
}
