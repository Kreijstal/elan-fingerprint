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
 * elan_enroll_sim: offline enroll -> verify simulation on recorded sessions,
 * using the driver's own pipeline (elan_stitch_new, elan_sift_extract,
 * serialize/deserialize, elan_sift_match) and its swipe/strip/feature gates.
 *
 *   elan-enroll-sim <genuine-session-frames-dir> <impostor-frames-dir>... [-- draws]
 */
#include <glib.h>
#include <glib/gstdio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "drivers_api.h"
#include "elan_sift.h"
#include "drivers/elan_stitch.h"
#include "drivers/elan.h"
#include "fpi-print.h"

typedef struct
{
  GBytes *blob;      /* serialized features, NULL if swipe unusable */
  int     frames, w, h, nfeat;
  const char *why;
} Swipe;

static int cmpstr (gconstpointer a, gconstpointer b);

static GPtrArray *
list_swipes (const char *dir)
{
  GDir *d = g_dir_open (dir, 0, NULL);
  const char *n;
  GHashTable *seen = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  GPtrArray *out = g_ptr_array_new_with_free_func (g_free);

  while ((n = g_dir_read_name (d)))
    {
      char pfx[8];

      memcpy (pfx, n, 4);
      pfx[4] = 0;
      if (pfx[0] == 's' && !g_hash_table_contains (seen, pfx))
        {
          g_hash_table_add (seen, g_strdup (pfx));
          g_ptr_array_add (out, g_strdup (pfx));
        }
    }
  g_dir_close (d);
  g_hash_table_destroy (seen);
  g_ptr_array_sort (out, cmpstr);
  return out;
}

static int
cmpstr (gconstpointer a, gconstpointer b)
{
  return strcmp (*(char **) a, *(char **) b);
}

static Swipe *
process (const char *dir, const char *pfx)
{
  Swipe *s = g_new0 (Swipe, 1);
  GDir *d = g_dir_open (dir, 0, NULL);
  const char *n;
  GPtrArray *names = g_ptr_array_new_with_free_func (g_free);
  GPtrArray *raw = g_ptr_array_new_with_free_func (g_free);
  int fw = 0, fh = 0;

  while ((n = g_dir_read_name (d)))
    if (g_str_has_prefix (n, pfx))
      g_ptr_array_add (names, g_strdup (n));
  g_dir_close (d);
  g_ptr_array_sort (names, cmpstr);
  for (guint i = 0; i < names->len; i++)
    {
      unsigned w, h;
      const char *nm = names->pdata[i], *x = strrchr (nm, '-');
      g_autofree char *path = g_build_filename (dir, nm, NULL);
      g_autofree char *buf = NULL;
      gsize len;

      if (sscanf (x + 1, "%ux%u", &w, &h) != 2 ||
          !g_file_get_contents (path, &buf, &len, NULL) || len != w * h * 2)
        continue;
      fw = w;
      fh = h;
      g_ptr_array_add (raw, g_memdup2 (buf, len));
    }
  g_ptr_array_free (names, TRUE);
  s->frames = raw->len;

  /* driver gates: ELAN_MIN_FRAMES before stitching */
  if (s->frames < ELAN_MIN_FRAMES)
    {
      s->why = "too few frames";
      goto out;
    }
  /* driver drops the newest ELAN_SKIP_LAST_FRAMES (= last chronologically) */
  guint n_use = raw->len > ELAN_SKIP_LAST_FRAMES ? raw->len - ELAN_SKIP_LAST_FRAMES : raw->len;
  struct elan_stitch_cfg cfg = { .frame_width = fw, .frame_height = fh };
  FpImage *img = elan_stitch_new (&cfg, (unsigned short **) raw->pdata, n_use, TRUE, 1);

  if (img)
    img->flags &= ~FPI_IMAGE_PARTIAL;
  if (!img || img->width < ELAN_MIN_STRIP_WIDTH || img->height < ELAN_MIN_STRIP_HEIGHT)
    {
      s->why = "strip too small";
      g_clear_object (&img);
      goto out;
    }
  s->w = img->width;
  s->h = img->height;
  ElanSift *f = elan_sift_extract (img->data, img->width, img->height);

  s->nfeat = f->n;
  if (f->n < ELAN_MIN_FEATURES)
    s->why = "too few features";
  else
    s->blob = elan_sift_serialize (f);
  elan_sift_free (f);
  g_object_unref (img);
out:
  g_ptr_array_free (raw, TRUE);
  return s;
}

static int
score_blobs (GBytes *enrolled, GBytes *probe)
{
  ElanSiftParams p;
  gsize al, bl;
  const guint8 *ad = g_bytes_get_data (enrolled, &al), *bd = g_bytes_get_data (probe, &bl);
  ElanSift *a = elan_sift_deserialize (ad, al), *b = elan_sift_deserialize (bd, bl);
  int sc = 0;

  elan_sift_params_default (&p);
  if (a && b)
    sc = elan_sift_match (a, b, &p);
  elan_sift_free (a);
  elan_sift_free (b);
  return sc;
}

/* RAW print accumulation + serialize/deserialize round trip (what fprintd stores) */
static int
selfcheck_raw_print (void)
{
  GVariantBuilder b;
  g_autoptr(GVariant) empty = NULL;
  FpPrint *tmpl = g_object_new (FP_TYPE_PRINT, "driver", "elan", "device-id", "x", NULL);
  guchar *data = NULL;
  gsize len = 0;
  g_autoptr(GError) err = NULL;

  fpi_print_set_type (tmpl, FPI_PRINT_RAW);
  g_variant_builder_init (&b, G_VARIANT_TYPE ("aay"));
  empty = g_variant_ref_sink (g_variant_builder_end (&b));
  g_object_set (tmpl, "fpi-data", empty, NULL);

  for (int i = 0; i < 3; i++)
    {
      FpPrint *add = g_object_new (FP_TYPE_PRINT, "driver", "elan", "device-id", "x", NULL);
      guint8 blob[5] = { i, i, i, i, i };
      GVariantBuilder ab;
      GVariant *d;

      fpi_print_set_type (add, FPI_PRINT_RAW);
      g_variant_builder_init (&ab, G_VARIANT_TYPE ("aay"));
      g_variant_builder_add_value (&ab, g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE, blob, 5, 1));
      d = g_variant_ref_sink (g_variant_builder_end (&ab));
      g_object_set (add, "fpi-data", d, NULL);
      fpi_print_add_print (tmpl, add);
      g_variant_unref (d);
      g_object_unref (add);
    }
  if (!fp_print_serialize (tmpl, &data, &len, &err))
    return 1;
  FpPrint *back = fp_print_deserialize (data, len, &err);
  GVariant *bd = NULL;

  if (!back)
    return 2;
  g_object_get (back, "fpi-data", &bd, NULL);
  printf ("selfcheck RAW print: serialized %" G_GSIZE_FORMAT " bytes, %" G_GSIZE_FORMAT " scans after round trip, equal=%d\n",
          len, g_variant_n_children (bd), fp_print_equal (tmpl, back));
  return g_variant_n_children (bd) == 3 && fp_print_equal (tmpl, back) ? 0 : 3;
}

int
main (int argc, char **argv)
{
  if (selfcheck_raw_print () != 0)
    {
      fprintf (stderr, "RAW print self-check FAILED\n");
      return 1;
    }
  int ndraw = 200, nenroll = 10;
  GPtrArray *gen = g_ptr_array_new (), *imp = g_ptr_array_new ();
  int usable_g = 0, total_g = 0, usable_i = 0, total_i = 0;

  if (argc < 3)
    return 2;
  for (int si = 1; si < argc; si++)
    {
      GPtrArray *names = list_swipes (argv[si]);
      GPtrArray *dst = si == 1 ? gen : imp;

      for (guint i = 0; i < names->len; i++)
        {
          Swipe *s = process (argv[si], names->pdata[i]);

          if (si == 1)
            total_g++;
          else
            total_i++;
          if (s->blob)
            {
              g_ptr_array_add (dst, s);
              if (si == 1)
                usable_g++;
              else
                usable_i++;
            }
          else
            printf ("  [%s %s] rejected: %s (%d frames, strip %dx%d, %d feat)\n", si == 1 ? "G" : "I",
                    (char *) names->pdata[i], s->why, s->frames, s->w, s->h, s->nfeat);
        }
    }
  printf ("usable genuine swipes %d/%d, impostor swipes %d/%d\n", usable_g, total_g, usable_i, total_i);

  /* precompute full score matrix: every genuine x genuine, genuine x impostor */
  int G = gen->len, I = imp->len;
  int *gg = g_new0 (int, G * G), *gi = g_new0 (int, G * I);

  for (int a = 0; a < G; a++)
    {
      for (int b = a + 1; b < G; b++)
        gg[a * G + b] = gg[b * G + a] = score_blobs (((Swipe *) gen->pdata[a])->blob, ((Swipe *) gen->pdata[b])->blob);
      for (int b = 0; b < I; b++)
        gi[a * I + b] = score_blobs (((Swipe *) gen->pdata[a])->blob, ((Swipe *) imp->pdata[b])->blob);
    }

  int thr_list[] = { 6, 8, 10, 12 };

  /* A) deterministic: enroll first N usable genuine swipes (what a user does first) */
  printf ("\nA) enroll with the FIRST %d usable genuine swipes (chronological), verify the rest\n", nenroll);
  for (guint t = 0; t < G_N_ELEMENTS (thr_list); t++)
    {
      int ga = 0, gn = 0, ia = 0, in_ = 0;

      for (int p = nenroll; p < G; p++)
        {
          int best = 0;

          for (int e = 0; e < nenroll && e < G; e++)
            best = MAX (best, gg[p * G + e]);
          gn++;
          ga += best >= thr_list[t];
        }
      for (int p = 0; p < I; p++)
        {
          int best = 0;

          for (int e = 0; e < nenroll && e < G; e++)
            best = MAX (best, gi[e * I + p]);
          in_++;
          ia += best >= thr_list[t];
        }
      printf ("   thr %2d: genuine accepted %d/%d (%.0f%%)   impostor accepted %d/%d (%.1f%%)\n",
              thr_list[t], ga, gn, gn ? 100.0 * ga / gn : 0, ia, in_, in_ ? 100.0 * ia / in_ : 0);
    }

  /* B) random enrollments */
  printf ("\nB) %d random enrollments of %d usable genuine swipes (mean over draws)\n", ndraw, nenroll);
  GRand *rnd = g_rand_new_with_seed (7);

  for (guint t = 0; t < G_N_ELEMENTS (thr_list); t++)
    {
      double gsum = 0, isum = 0;
      int worst_imp = 0;

      for (int d = 0; d < ndraw; d++)
        {
          int idx[256], n = G;
          gboolean in_enroll[256] = { 0 };

          for (int i = 0; i < G; i++)
            idx[i] = i;
          for (int i = 0; i < nenroll && i < G; i++)
            {
              int j = i + g_rand_int_range (rnd, 0, n - i);
              int tmp = idx[i];

              idx[i] = idx[j];
              idx[j] = tmp;
              in_enroll[idx[i]] = TRUE;
            }
          int ga = 0, gn = 0, ia = 0;

          for (int p = 0; p < G; p++)
            {
              if (in_enroll[p])
                continue;
              int best = 0;

              for (int i = 0; i < nenroll && i < G; i++)
                best = MAX (best, gg[p * G + idx[i]]);
              gn++;
              ga += best >= thr_list[t];
            }
          for (int p = 0; p < I; p++)
            {
              int best = 0;

              for (int i = 0; i < nenroll && i < G; i++)
                best = MAX (best, gi[idx[i] * I + p]);
              ia += best >= thr_list[t];
            }
          gsum += gn ? (double) ga / gn : 0;
          isum += I ? (double) ia / I : 0;
          worst_imp = MAX (worst_imp, ia);
        }
      printf ("   thr %2d: genuine accept %.1f%%   impostor accept %.2f%%  (worst draw: %d/%d impostor swipes)\n",
              thr_list[t], 100 * gsum / ndraw, 100 * isum / ndraw, worst_imp, I);
    }

  /* impostor score distribution against ALL genuine swipes */
  int hist[40] = { 0 };

  for (int p = 0; p < I; p++)
    for (int e = 0; e < G; e++)
      hist[MIN (gi[e * I + p], 39)]++;
  printf ("\nimpostor-vs-genuine pair score histogram (score:count): ");
  for (int i = 0; i < 20; i++)
    if (hist[i])
      printf ("%d:%d ", i, hist[i]);
  printf ("\n");
  return 0;
}
