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
 * elan_sweep: parameter-sweep evaluation on pre-stitched strips (made by
 * elan-dump-strips). Standalone (needs only glib + elan_sift.c) so the
 * extractor's compile-time knobs (-DELAN_SIFT_CONTRAST=... etc.) can be varied.
 *
 *   elan_sweep <strip-dir> [ratio pos_tol ang_tol max_rot]
 *
 * Strips named S0_*.pgm = genuine, S1_*, S2_* = two impostor sessions.
 * Prints one TSV line:
 *  nfeat_mean  maxImp  maxImp(sess1)  maxImp(sess2)  Gacc@T=maxImp+1 (%)
 *  Gacc@T=maxImp+3  Gacc@thr8  FAR@thr8 (%)  then a cross-session check:
 *  threshold learned on one impostor session (max+1) applied to the other,
 *  mean false-accepting swipes per draw. 400 random 10-swipe enrollments.
 */
#include <glib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../libfprint/elan_sift.h"

typedef struct { int sess; ElanSift *f; } Sw;

static guint8 *
read_pgm (const char *fn, int *w, int *h)
{
  FILE *f = fopen (fn, "rb");
  int mx;
  if (!f || fscanf (f, "P5 %d %d %d", w, h, &mx) != 3)
    return NULL;
  fgetc (f);
  guint8 *d = g_malloc ((gsize) *w * *h);
  if (fread (d, 1, (gsize) *w * *h, f) != (gsize) *w * *h)
    return NULL;
  fclose (f);
  return d;
}

static int cmp (gconstpointer a, gconstpointer b) { return strcmp (*(char **) a, *(char **) b); }

int
main (int argc, char **argv)
{
  ElanSiftParams p;
  GPtrArray *names = g_ptr_array_new ();
  GDir *d = g_dir_open (argv[1], 0, NULL);
  const char *n;
  GPtrArray *sw[3];
  double nfsum = 0;
  int nfn = 0;

  elan_sift_params_default (&p);
  if (argc > 2) p.dist_ratio = atof (argv[2]);
  if (argc > 3) p.pos_tol = atof (argv[3]);
  if (argc > 4) p.ang_tol = atof (argv[4]);
  if (argc > 5) p.max_rot = atof (argv[5]);
  while ((n = g_dir_read_name (d)))
    if (g_str_has_suffix (n, ".pgm"))
      g_ptr_array_add (names, g_strdup (n));
  g_ptr_array_sort (names, cmp);
  for (int i = 0; i < 3; i++)
    sw[i] = g_ptr_array_new ();
  for (guint i = 0; i < names->len; i++)
    {
      int w, h, s = names->pdata[i] ? ((char *) names->pdata[i])[1] - '0' : 0;
      g_autofree char *fn = g_build_filename (argv[1], names->pdata[i], NULL);
      guint8 *img = read_pgm (fn, &w, &h);
      if (!img) continue;
      ElanSift *f = elan_sift_extract (img, w, h);
      g_free (img);
      nfsum += f->n; nfn++;
      if (f->n < 20) { elan_sift_free (f); continue; }   /* driver ELAN_MIN_FEATURES gate */
      /* serialize round trip as the driver does */
      GBytes *b = elan_sift_serialize (f);
      gsize l; const guint8 *dd = g_bytes_get_data (b, &l);
      ElanSift *f2 = elan_sift_deserialize (dd, l);
      elan_sift_free (f); g_bytes_unref (b);
      g_ptr_array_add (sw[s], f2);
    }
  int G = sw[0]->len, I1 = sw[1]->len, I2 = sw[2]->len, I = I1 + I2;
  int *gg = g_new0 (int, G * G), *gi = g_new0 (int, G * I);
  for (int a = 0; a < G; a++)
    {
      for (int b = a + 1; b < G; b++)
        gg[a * G + b] = gg[b * G + a] = elan_sift_match (sw[0]->pdata[a], sw[0]->pdata[b], &p);
      for (int b = 0; b < I; b++)
        gi[a * I + b] = elan_sift_match (sw[0]->pdata[a], b < I1 ? sw[1]->pdata[b] : sw[2]->pdata[b - I1], &p);
    }
  int max1 = 0, max2 = 0;
  for (int a = 0; a < G; a++)
    for (int b = 0; b < I; b++)
      {
        if (b < I1) max1 = MAX (max1, gi[a * I + b]);
        else max2 = MAX (max2, gi[a * I + b]);
      }
  int maxi = MAX (max1, max2);
  int ND = 400, NE = 10;
  GRand *r = g_rand_new_with_seed (7);
  double ga1 = 0, ga3 = 0, ga8 = 0, far8 = 0, ga_x1 = 0, ga_x2 = 0, far_x1 = 0, far_x2 = 0;
  /* genuine accept using only the pair-level view as well */
  for (int dI = 0; dI < ND; dI++)
    {
      int idx[64]; gboolean en[64] = { 0 };
      for (int i = 0; i < G; i++) idx[i] = i;
      for (int i = 0; i < NE; i++)
        {
          int j = i + g_rand_int_range (r, 0, G - i), t = idx[i];
          idx[i] = idx[j]; idx[j] = t; en[idx[i]] = TRUE;
        }
      int gn = 0, c1 = 0, c3 = 0, c8 = 0, cx1 = 0, cx2 = 0;
      for (int pI = 0; pI < G; pI++)
        {
          if (en[pI]) continue;
          int best = 0;
          for (int i = 0; i < NE; i++) best = MAX (best, gg[pI * G + idx[i]]);
          gn++; c1 += best >= maxi + 1; c3 += best >= maxi + 3; c8 += best >= 8;
          cx1 += best >= max2 + 1;   /* threshold learned from impostor session 2 */
          cx2 += best >= max1 + 1;   /* threshold learned from impostor session 1 */
        }
      int f8 = 0, fx1 = 0, fx2 = 0;
      for (int q = 0; q < I; q++)
        {
          int best = 0;
          for (int i = 0; i < NE; i++) best = MAX (best, gi[idx[i] * I + q]);
          f8 += best >= 8;
          if (q < I1) fx1 += best >= max2 + 1;   /* test on session 1 with thr from session 2 */
          else fx2 += best >= max1 + 1;
        }
      ga1 += (double) c1 / gn; ga3 += (double) c3 / gn; ga8 += (double) c8 / gn;
      ga_x1 += (double) cx1 / gn; ga_x2 += (double) cx2 / gn;
      far8 += (double) f8 / I; far_x1 += fx1; far_x2 += fx2;
    }
  printf ("%.0f\t%d\t%d\t%d\t%.1f\t%.1f\t%.1f\t%.2f\t| x-sess: thr(from s2)=%d FA_on_s1=%.2f/%d G=%.1f ; thr(from s1)=%d FA_on_s2=%.2f/%d G=%.1f\n",
          nfsum / nfn, maxi, max1, max2, 100 * ga1 / ND, 100 * ga3 / ND, 100 * ga8 / ND, 100 * far8 / ND,
          max2 + 1, far_x1 / ND, I1, 100 * ga_x1 / ND, max1 + 1, far_x2 / ND, I2, 100 * ga_x2 / ND);
  return 0;
}
