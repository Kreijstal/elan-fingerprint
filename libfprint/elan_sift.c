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
 * elan_sift: self-contained SIFT-style features for small fingerprint strips.
 * See elan_sift.h.
 */
#include <math.h>
#include <string.h>
#include <stdlib.h>

#include "elan_sift.h"

#ifndef NS
#define NS 8                      /* gaussian levels (single octave)      */
#endif
#ifndef SIGMA0
#define SIGMA0 1.2f
#endif
#define DESC_D 4
#define DESC_N 8

#ifndef ELAN_SIFT_CONTRAST
#define ELAN_SIFT_CONTRAST 0.4f   /* DoG response threshold               */
#endif
#ifndef ELAN_SIFT_EDGE_R
#define ELAN_SIFT_EDGE_R 15.f
#endif
#ifndef ELAN_SIFT_HIST_W
#define ELAN_SIFT_HIST_W 3.0f     /* descriptor bin width in sigmas       */
#endif
#ifndef ELAN_SIFT_MAX_KP
#define ELAN_SIFT_MAX_KP 800
#endif

void
elan_sift_params_default (ElanSiftParams *p)
{
  p->dist_ratio = 0.85f;
  p->pos_tol = 3.0f;
  p->ang_tol = 0.6f;
  p->max_rot = 0.7f;      /* ~40 degrees */
  p->max_matches = 400;
}

/* ---- gaussian blur ---------------------------------------------------- */
static void
gauss_blur (const float *in, float *out, int w, int h, float sigma)
{
  int r = (int) ceilf (3.f * sigma);
  float *k = g_malloc ((2 * r + 1) * sizeof (float));
  float *tmp = g_malloc ((gsize) w * h * sizeof (float));
  float sum = 0;

  for (int i = -r; i <= r; i++)
    {
      k[i + r] = expf (-(i * i) / (2.f * sigma * sigma));
      sum += k[i + r];
    }
  for (int i = 0; i < 2 * r + 1; i++)
    k[i] /= sum;

  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++)
      {
        float s = 0;

        for (int i = -r; i <= r; i++)
          {
            int xx = x + i;

            xx = xx < 0 ? 0 : (xx >= w ? w - 1 : xx);
            s += k[i + r] * in[y * w + xx];
          }
        tmp[y * w + x] = s;
      }
  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++)
      {
        float s = 0;

        for (int i = -r; i <= r; i++)
          {
            int yy = y + i;

            yy = yy < 0 ? 0 : (yy >= h ? h - 1 : yy);
            s += k[i + r] * tmp[yy * w + x];
          }
        out[y * w + x] = s;
      }
  g_free (tmp);
  g_free (k);
}

/* chamfer distance (px) to the nearest invalid pixel or image border */
static float *
distance_to_invalid (const guint8 *valid, int w, int h)
{
  float *d = g_malloc ((gsize) w * h * sizeof (float));
  const float big = 1e6f;

  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++)
      d[y * w + x] = valid[y * w + x] ? big : 0.f;

  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++)
      {
        float v = d[y * w + x];

        if (x == 0 || y == 0 || x == w - 1 || y == h - 1)
          v = MIN (v, 1.f);
        if (x > 0)
          v = MIN (v, d[y * w + x - 1] + 1.f);
        if (y > 0)
          {
            v = MIN (v, d[(y - 1) * w + x] + 1.f);
            if (x > 0)
              v = MIN (v, d[(y - 1) * w + x - 1] + 1.414f);
            if (x < w - 1)
              v = MIN (v, d[(y - 1) * w + x + 1] + 1.414f);
          }
        d[y * w + x] = v;
      }
  for (int y = h - 1; y >= 0; y--)
    for (int x = w - 1; x >= 0; x--)
      {
        float v = d[y * w + x];

        if (x < w - 1)
          v = MIN (v, d[y * w + x + 1] + 1.f);
        if (y < h - 1)
          {
            v = MIN (v, d[(y + 1) * w + x] + 1.f);
            if (x < w - 1)
              v = MIN (v, d[(y + 1) * w + x + 1] + 1.414f);
            if (x > 0)
              v = MIN (v, d[(y + 1) * w + x - 1] + 1.414f);
          }
        d[y * w + x] = v;
      }
  return d;
}

typedef struct
{
  float x, y, scale;
  int   level;
} Cand;

static inline float
wrap_pi (float a)
{
  while (a > G_PI)
    a -= 2 * G_PI;
  while (a < -G_PI)
    a += 2 * G_PI;
  return a;
}

static void
grad_at (const float *g, const guint8 *valid, int w, int h, int x, int y,
         float *mag, float *ori)
{
  if (x < 1 || y < 1 || x >= w - 1 || y >= h - 1 ||
      !valid[y * w + x] || !valid[y * w + x - 1] || !valid[y * w + x + 1] ||
      !valid[(y - 1) * w + x] || !valid[(y + 1) * w + x])
    {
      *mag = 0;
      *ori = 0;
      return;
    }
  float gx = g[y * w + x + 1] - g[y * w + x - 1];
  float gy = g[(y + 1) * w + x] - g[(y - 1) * w + x];

  *mag = sqrtf (gx * gx + gy * gy);
  *ori = atan2f (gy, gx);
}

ElanSift *
elan_sift_extract (const guint8 *img, int w, int h)
{
  gsize n = (gsize) w * h;
  guint8 *valid = g_malloc (n);
  float *base = g_malloc (n * sizeof (float));
  float *gs[NS];
  float *dog[NS - 1];
  float *dist;
  GArray *cands = g_array_new (FALSE, FALSE, sizeof (Cand));
  GArray *kps = g_array_new (FALSE, FALSE, sizeof (ElanSiftKp));
  GArray *descs = g_array_new (FALSE, FALSE, ELAN_SIFT_DESC_LEN);
  float sigmas[NS];

  for (gsize i = 0; i < n; i++)
    {
      valid[i] = img[i] != 255;
      base[i] = valid[i] ? (float) img[i] - 128.f : 0.f;
    }
  dist = distance_to_invalid (valid, w, h);

  for (int k = 0; k < NS; k++)
    {
      sigmas[k] = SIGMA0 * powf (2.f, k / 3.f);
      gs[k] = g_malloc (n * sizeof (float));
      gauss_blur (base, gs[k], w, h, sigmas[k]);
    }
  for (int k = 0; k < NS - 1; k++)
    {
      dog[k] = g_malloc (n * sizeof (float));
      for (gsize i = 0; i < n; i++)
        dog[k][i] = gs[k + 1][i] - gs[k][i];
    }

  /* --- extrema ------------------------------------------------------- */
  float edge_r = ELAN_SIFT_EDGE_R;
  float edge_thr = (edge_r + 1) * (edge_r + 1) / edge_r;

  for (int k = 1; k <= NS - 3; k++)
    {
      float margin = 2.f * sigmas[k] + 2.f;

      for (int y = 2; y < h - 2; y++)
        for (int x = 2; x < w - 2; x++)
          {
            float v = dog[k][y * w + x];
            gboolean is_max, is_min;

            if (fabsf (v) < ELAN_SIFT_CONTRAST)
              continue;
            if (dist[y * w + x] < margin)
              continue;
            is_max = is_min = TRUE;
            for (int dk = -1; dk <= 1 && (is_max || is_min); dk++)
              for (int dy = -1; dy <= 1 && (is_max || is_min); dy++)
                for (int dx = -1; dx <= 1; dx++)
                  {
                    if (!dk && !dy && !dx)
                      continue;
                    float o = dog[k + dk][(y + dy) * w + x + dx];

                    if (o >= v)
                      is_max = FALSE;
                    if (o <= v)
                      is_min = FALSE;
                  }
            if (!is_max && !is_min)
              continue;

            const float *d = dog[k];
            float dxx = d[y * w + x + 1] + d[y * w + x - 1] - 2 * v;
            float dyy = d[(y + 1) * w + x] + d[(y - 1) * w + x] - 2 * v;
            float dxy = (d[(y + 1) * w + x + 1] - d[(y + 1) * w + x - 1] -
                         d[(y - 1) * w + x + 1] + d[(y - 1) * w + x - 1]) * 0.25f;
            float tr = dxx + dyy, det = dxx * dyy - dxy * dxy;

            if (det <= 0 || tr * tr * edge_r >= (edge_r + 1) * (edge_r + 1) * det)
              continue;
            (void) edge_thr;

            Cand c = { x, y, sigmas[k], k };

            g_array_append_val (cands, c);
          }
    }

  /* --- orientation + descriptor -------------------------------------- */
  for (guint ci = 0; ci < cands->len && (int) kps->len < ELAN_SIFT_MAX_KP; ci++)
    {
      Cand c = g_array_index (cands, Cand, ci);
      const float *g = gs[c.level];
      float hist[36] = { 0 };
      int rad = (int) roundf (3.f * 1.5f * c.scale);
      float sg = 1.5f * c.scale;

      for (int dy = -rad; dy <= rad; dy++)
        for (int dx = -rad; dx <= rad; dx++)
          {
            int xx = (int) c.x + dx, yy = (int) c.y + dy;
            float mag, ori;

            if (dx * dx + dy * dy > rad * rad)
              continue;
            grad_at (g, valid, w, h, xx, yy, &mag, &ori);
            if (mag <= 0)
              continue;
            float wgt = expf (-(dx * dx + dy * dy) / (2 * sg * sg));
            int bin = (int) roundf (ori * 36.f / (2 * G_PI));

            bin = ((bin % 36) + 36) % 36;
            hist[bin] += wgt * mag;
          }
      for (int pass = 0; pass < 2; pass++)
        {
          float t[36];

          for (int i = 0; i < 36; i++)
            t[i] = (hist[(i + 34) % 36] + hist[(i + 2) % 36] +
                    4 * (hist[(i + 35) % 36] + hist[(i + 1) % 36]) + 6 * hist[i]) / 16.f;
          memcpy (hist, t, sizeof (t));
        }
      float hmax = 0;

      for (int i = 0; i < 36; i++)
        hmax = MAX (hmax, hist[i]);
      if (hmax <= 1e-6f)
        continue;

      int nori = 0;

      for (int i = 0; i < 36 && nori < 2; i++)
        {
          float l = hist[(i + 35) % 36], m = hist[i], r = hist[(i + 1) % 36];

          if (m > l && m > r && m >= 0.8f * hmax)
            {
              float off = 0.5f * (l - r) / (l - 2 * m + r);
              float theta = ((i + off + 0.5f) * 2 * G_PI / 36.f);
              float hist_w, cs, sn;
              float dh[(DESC_D + 2) * (DESC_D + 2) * (DESC_N + 2)];

              theta = wrap_pi (theta);
              nori++;

              /* descriptor */
              memset (dh, 0, sizeof (dh));
              hist_w = ELAN_SIFT_HIST_W * c.scale;
              cs = cosf (theta);
              sn = sinf (theta);
              int drad = (int) roundf (hist_w * 1.4142f * (DESC_D + 1) * 0.5f);

              for (int dy = -drad; dy <= drad; dy++)
                for (int dx = -drad; dx <= drad; dx++)
                  {
                    float rx = (cs * dx + sn * dy) / hist_w;
                    float ry = (-sn * dx + cs * dy) / hist_w;
                    float rb = ry + DESC_D / 2.f - 0.5f;
                    float cb = rx + DESC_D / 2.f - 0.5f;
                    float mag, ori;

                    if (rb <= -1 || rb >= DESC_D || cb <= -1 || cb >= DESC_D)
                      continue;
                    grad_at (g, valid, w, h, (int) c.x + dx, (int) c.y + dy, &mag, &ori);
                    if (mag <= 0)
                      continue;
                    float wgt = expf (-(rx * rx + ry * ry) / (0.5f * DESC_D * DESC_D));
                    float ob = wrap_pi (ori - theta) * DESC_N / (2 * G_PI);

                    if (ob < 0)
                      ob += DESC_N;
                    int r0 = (int) floorf (rb), c0 = (int) floorf (cb), o0 = (int) floorf (ob);
                    float fr = rb - r0, fc = cb - c0, fo = ob - o0;
                    float v = wgt * mag;

                    for (int a = 0; a < 2; a++)
                      for (int b = 0; b < 2; b++)
                        for (int o = 0; o < 2; o++)
                          {
                            float wt = v * (a ? fr : 1 - fr) * (b ? fc : 1 - fc) * (o ? fo : 1 - fo);
                            int rr = r0 + a + 1, cc = c0 + b + 1, oo = (o0 + o) % DESC_N;

                            dh[(rr * (DESC_D + 2) + cc) * (DESC_N + 2) + oo] += wt;
                          }
                  }

              float desc[ELAN_SIFT_DESC_LEN];
              int idx = 0;

              for (int rr = 1; rr <= DESC_D; rr++)
                for (int cc = 1; cc <= DESC_D; cc++)
                  for (int oo = 0; oo < DESC_N; oo++)
                    desc[idx++] = dh[(rr * (DESC_D + 2) + cc) * (DESC_N + 2) + oo];

              float nrm = 0;

              for (int j = 0; j < ELAN_SIFT_DESC_LEN; j++)
                nrm += desc[j] * desc[j];
              nrm = sqrtf (nrm);
              if (nrm < 1e-6f)
                continue;
              float nrm2 = 0;

              for (int j = 0; j < ELAN_SIFT_DESC_LEN; j++)
                {
                  desc[j] = MIN (desc[j] / nrm, 0.2f);
                  nrm2 += desc[j] * desc[j];
                }
              nrm2 = sqrtf (nrm2);

              guint8 du[ELAN_SIFT_DESC_LEN];

              for (int j = 0; j < ELAN_SIFT_DESC_LEN; j++)
                {
                  float q = desc[j] / nrm2 * 512.f;

                  du[j] = (guint8) (q > 255.f ? 255 : q);
                }
              ElanSiftKp kp = { c.x, c.y, c.scale, theta };

              g_array_append_val (kps, kp);
              g_array_append_val (descs, du);
            }
        }
    }

  ElanSift *s = g_new0 (ElanSift, 1);

  s->n = kps->len;
  s->kp = (ElanSiftKp *) g_array_free (kps, FALSE);
  s->desc = (guint8 *) g_array_free (descs, FALSE);
  g_array_free (cands, TRUE);

  for (int k = 0; k < NS; k++)
    g_free (gs[k]);
  for (int k = 0; k < NS - 1; k++)
    g_free (dog[k]);
  g_free (dist);
  g_free (base);
  g_free (valid);
  return s;
}

void
elan_sift_free (ElanSift *s)
{
  if (!s)
    return;
  g_free (s->kp);
  g_free (s->desc);
  g_free (s);
}

/* ---- matching --------------------------------------------------------- */
typedef struct
{
  int   a, b;
  float ratio;
} Corr;

static int
cmp_corr (const void *x, const void *y)
{
  float a = ((const Corr *) x)->ratio, b = ((const Corr *) y)->ratio;

  return (a > b) - (a < b);
}

int
elan_sift_match (const ElanSift *A, const ElanSift *B, const ElanSiftParams *p)
{
  if (!A || !B || A->n < 3 || B->n < 3)
    return 0;

  Corr *corr = g_malloc (sizeof (Corr) * A->n);
  int nc = 0;

  for (int i = 0; i < A->n; i++)
    {
      const guint8 *da = A->desc + (gsize) i * ELAN_SIFT_DESC_LEN;
      guint best = G_MAXUINT, second = G_MAXUINT;
      int bj = -1;

      for (int j = 0; j < B->n; j++)
        {
          const guint8 *db = B->desc + (gsize) j * ELAN_SIFT_DESC_LEN;
          guint d = 0;

          for (int k = 0; k < ELAN_SIFT_DESC_LEN; k++)
            {
              int e = (int) da[k] - (int) db[k];

              d += e * e;
            }
          if (d < best)
            {
              second = best;
              best = d;
              bj = j;
            }
          else if (d < second)
            second = d;
        }
      if (bj >= 0 && second != G_MAXUINT &&
          sqrtf ((float) best) < p->dist_ratio * sqrtf ((float) second))
        {
          corr[nc].a = i;
          corr[nc].b = bj;
          corr[nc].ratio = sqrtf ((float) best) / MAX (1e-6f, sqrtf ((float) second));
          nc++;
        }
    }
  if (nc < 3)
    {
      g_free (corr);
      return 0;
    }
  qsort (corr, nc, sizeof (Corr), cmp_corr);
  if (nc > p->max_matches)
    nc = p->max_matches;

  int best_count = 0;

  for (int h = 0; h < nc; h++)
    {
      const ElanSiftKp *ka = &A->kp[corr[h].a], *kb = &B->kp[corr[h].b];
      float th = wrap_pi (kb->ori - ka->ori);

      if (fabsf (th) > p->max_rot)
        continue;

      for (int pass = 0; pass < 2; pass++)
        {
          float c = cosf (th), s = sinf (th);
          float tx = kb->x - (c * ka->x - s * ka->y);
          float ty = kb->y - (s * ka->x + c * ka->y);
          int cnt = 0;
          float sx = 0, sy = 0, sc_ = 0, ss_ = 0;
          float rtx = 0, rty = 0;
          int idx[1024];

          for (int j = 0; j < nc && cnt < 1024; j++)
            {
              const ElanSiftKp *a = &A->kp[corr[j].a], *b = &B->kp[corr[j].b];
              float px = c * a->x - s * a->y + tx, py = s * a->x + c * a->y + ty;
              float ex = px - b->x, ey = py - b->y;

              if (ex * ex + ey * ey > p->pos_tol * p->pos_tol)
                continue;
              if (fabsf (wrap_pi (b->ori - a->ori - th)) > p->ang_tol)
                continue;
              idx[cnt++] = j;
            }
          if (cnt > best_count)
            best_count = cnt;
          if (pass == 1 || cnt < 3)
            break;

          /* refine rotation/translation on the inliers and recount */
          for (int m = 0; m < cnt; m++)
            {
              const ElanSiftKp *a = &A->kp[corr[idx[m]].a], *b = &B->kp[corr[idx[m]].b];
              float d = wrap_pi (b->ori - a->ori);

              sc_ += cosf (d);
              ss_ += sinf (d);
              (void) sx;
              (void) sy;
            }
          th = atan2f (ss_, sc_);
          (void) rtx;
          (void) rty;
          if (fabsf (th) > p->max_rot)
            break;
          {
            /* translation by centroid alignment under the refined rotation */
            float ca = cosf (th), sa = sinf (th);
            float mxa = 0, mya = 0, mxb = 0, myb = 0;

            for (int m = 0; m < cnt; m++)
              {
                const ElanSiftKp *a = &A->kp[corr[idx[m]].a], *b = &B->kp[corr[idx[m]].b];

                mxa += a->x; mya += a->y; mxb += b->x; myb += b->y;
              }
            mxa /= cnt; mya /= cnt; mxb /= cnt; myb /= cnt;
            tx = mxb - (ca * mxa - sa * mya);
            ty = myb - (sa * mxa + ca * mya);
            c = ca;
            s = sa;
            cnt = 0;
            for (int j = 0; j < nc; j++)
              {
                const ElanSiftKp *a = &A->kp[corr[j].a], *b = &B->kp[corr[j].b];
                float px = c * a->x - s * a->y + tx, py = s * a->x + c * a->y + ty;
                float ex = px - b->x, ey = py - b->y;

                if (ex * ex + ey * ey > p->pos_tol * p->pos_tol)
                  continue;
                if (fabsf (wrap_pi (b->ori - a->ori - th)) > p->ang_tol)
                  continue;
                cnt++;
              }
            if (cnt > best_count)
              best_count = cnt;
          }
          break;
        }
    }
  g_free (corr);
  return best_count;
}

/* ---- serialisation ----------------------------------------------------- */
#define ESF_MAGIC 0x31465345u   /* 'ESF1' */

GBytes *
elan_sift_serialize (const ElanSift *s)
{
  gsize len = 8 + (gsize) s->n * (sizeof (ElanSiftKp) + ELAN_SIFT_DESC_LEN);
  guint8 *buf = g_malloc (len);
  guint32 hdr[2] = { ESF_MAGIC, (guint32) s->n };

  memcpy (buf, hdr, 8);
  memcpy (buf + 8, s->kp, (gsize) s->n * sizeof (ElanSiftKp));
  memcpy (buf + 8 + (gsize) s->n * sizeof (ElanSiftKp), s->desc, (gsize) s->n * ELAN_SIFT_DESC_LEN);
  return g_bytes_new_take (buf, len);
}

ElanSift *
elan_sift_deserialize (const guint8 *data, gsize len)
{
  guint32 hdr[2];

  if (len < 8)
    return NULL;
  memcpy (hdr, data, 8);
  if (hdr[0] != ESF_MAGIC)
    return NULL;
  gsize n = hdr[1];

  if (len != 8 + n * (sizeof (ElanSiftKp) + ELAN_SIFT_DESC_LEN))
    return NULL;

  ElanSift *s = g_new0 (ElanSift, 1);

  s->n = n;
  s->kp = g_memdup2 (data + 8, n * sizeof (ElanSiftKp));
  s->desc = g_memdup2 (data + 8 + n * sizeof (ElanSiftKp), n * ELAN_SIFT_DESC_LEN);
  return s;
}
