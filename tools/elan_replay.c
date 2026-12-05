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
 * elan_replay: replay recorded raw ELAN swipe frames (written by the driver
 * when ELAN_DUMP_DIR is set) through the stitcher + NBIS and score pairs.
 *
 *   elan-replay <frames-dir> <out-dir> <algo> <genuine-swipes> <impostor-swipes>
 *     algo: baseline | new
 *     swipes: comma separated swipe numbers, e.g. 4,5,6,7  (use "-" for none)
 *
 * Prints a score matrix and genuine/impostor statistics, and writes each
 * stitched image to <out-dir>/swipeNNN.pgm.
 */
#include <glib.h>
#include <glib/gstdio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "drivers_api.h"
#include "fpi-print.h"
#include "fp-print-private.h"
#include "nbis/include/bozorth.h"
#include "drivers/elan_stitch.h"

#define BOZORTH3_DEFAULT_THRESHOLD 40

typedef struct
{
  int            num;
  int            w, h;
  GPtrArray     *raw;   /* unsigned short*, chronological */
} Swipe;

static int
cmp_int (const void *a, const void *b)
{
  return *(const int *) a - *(const int *) b;
}

static Swipe *
load_swipe (const char *dir, int num)
{
  g_autofree char *pfx = g_strdup_printf ("s%03d-f", num);
  GDir *d = g_dir_open (dir, 0, NULL);
  const char *name;
  GPtrArray *names = g_ptr_array_new_with_free_func (g_free);
  Swipe *s = g_new0 (Swipe, 1);

  s->num = num;
  s->raw = g_ptr_array_new_with_free_func (g_free);
  while ((name = g_dir_read_name (d)))
    if (g_str_has_prefix (name, pfx))
      g_ptr_array_add (names, g_strdup (name));
  g_dir_close (d);
  /* sort by name (frame index is zero padded) */
  for (guint i = 0; i < names->len; i++)
    for (guint j = i + 1; j < names->len; j++)
      if (strcmp (names->pdata[i], names->pdata[j]) > 0)
        {
          gpointer t = names->pdata[i];
          names->pdata[i] = names->pdata[j];
          names->pdata[j] = t;
        }
  for (guint i = 0; i < names->len; i++)
    {
      const char *n = names->pdata[i];
      unsigned w, h;
      const char *x = strrchr (n, '-');
      if (sscanf (x + 1, "%ux%u", &w, &h) != 2)
        continue;
      g_autofree char *path = g_build_filename (dir, n, NULL);
      g_autofree char *buf = NULL;
      gsize len;
      if (!g_file_get_contents (path, &buf, &len, NULL) || len != w * h * 2)
        continue;
      s->w = w;
      s->h = h;
      g_ptr_array_add (s->raw, g_memdup2 (buf, len));
    }
  g_ptr_array_free (names, TRUE);
  return s;
}

static void
save_pgm (FpImage *img, const char *path)
{
  FILE *f = fopen (path, "wb");

  fprintf (f, "P5\n%u %u\n255\n", img->width, img->height);
  fwrite (img->data, 1, img->width * img->height, f);
  fclose (f);
}

static GMainLoop *loop;
static void
minutiae_done (GObject *src, GAsyncResult *res, gpointer data)
{
  fp_image_detect_minutiae_finish (FP_IMAGE (src), res, NULL);
  g_main_loop_quit (loop);
}

typedef struct
{
  int      num;
  FpImage *img;
  struct xyt_struct *xyt;
  int      nminutiae;
} Result;

static Result *
process_swipe (Swipe *s, const char *outdir, const char *algo)
{
  Result *r = g_new0 (Result, 1);
  struct elan_stitch_cfg cfg = { .frame_width = s->w, .frame_height = s->h };
  GPtrArray *raw = s->raw;
  /* driver semantics: frames list is newest-first and ELAN_SKIP_LAST_FRAMES
   * (2) newest ones are dropped, i.e. the final two chronological frames. */
  guint n = raw->len > 2 ? raw->len - 2 : raw->len;

  r->num = s->num;
  r->img = elan_stitch_run (&cfg, (unsigned short **) raw->pdata, n, algo);
  if (!r->img)
    return r;

  g_autofree char *p = g_strdup_printf ("%s/swipe%03d.pgm", outdir, s->num);
  save_pgm (r->img, p);

  loop = g_main_loop_new (NULL, FALSE);
  fp_image_detect_minutiae (r->img, NULL, minutiae_done, NULL);
  g_main_loop_run (loop);
  g_main_loop_unref (loop);

  GPtrArray *m = fp_image_get_minutiae (r->img);
  r->nminutiae = m ? m->len : 0;
  {
    gsize bl = 0;
    const guchar *bin = fp_image_get_binarized (r->img, &bl);

    if (bin)
      {
        g_autofree char *bp = g_strdup_printf ("%s/swipe%03d.bin.pgm", outdir, s->num);
        FILE *bf = fopen (bp, "wb");

        fprintf (bf, "P5\n%u %u\n255\n", r->img->width, r->img->height);
        for (gsize i = 0; i < bl; i++)
          fputc (bin[i] ? 255 : 0, bf);
        fclose (bf);
      }
  }
  {
    g_autofree char *mp = g_strdup_printf ("%s/swipe%03d.min", outdir, s->num);
    FILE *mf = fopen (mp, "w");

    for (guint i = 0; m && i < m->len; i++)
      {
        struct fp_minutia *mi = g_ptr_array_index (m, i);

        fprintf (mf, "%d %d %d %.2f\n", mi->x, mi->y, mi->type, mi->reliability);
      }
    fclose (mf);
  }
  if (r->nminutiae > 0)
    {
      FpPrint *pr = g_object_new (FP_TYPE_PRINT, "driver", "elan", "device-id", "replay", NULL);
      g_autoptr(GError) err = NULL;

      fpi_print_set_type (pr, FPI_PRINT_NBIS);
      if (fpi_print_add_from_image (pr, r->img, &err))
        r->xyt = g_ptr_array_index (pr->prints, 0);
    }
  return r;
}

static int
score (Result *probe, Result *gallery)
{
  if (!probe->xyt || !gallery->xyt)
    return 0;
  int plen = bozorth_probe_init (probe->xyt);

  return bozorth_to_gallery (plen, probe->xyt, gallery->xyt);
}

static GArray *
parse_list (const char *s)
{
  GArray *a = g_array_new (FALSE, FALSE, sizeof (int));

  if (strcmp (s, "-") == 0)
    return a;
  char **v = g_strsplit (s, ",", -1);
  for (int i = 0; v[i]; i++)
    {
      int x = atoi (v[i]);
      g_array_append_val (a, x);
    }
  g_strfreev (v);
  return a;
}

int
main (int argc, char **argv)
{
  if (argc < 6)
    {
      fprintf (stderr, "usage: %s frames-dir out-dir algo genuine impostor\n", argv[0]);
      return 2;
    }
  const char *dir = argv[1], *out = argv[2], *algo = argv[3];
  GArray *gen = parse_list (argv[4]), *imp = parse_list (argv[5]);
  g_mkdir_with_parents (out, 0755);

  GPtrArray *gr = g_ptr_array_new (), *ir = g_ptr_array_new ();
  printf ("algo=%s\nswipe  frames  img(WxH)  minutiae\n", algo);
  for (guint pass = 0; pass < 2; pass++)
    {
      GArray *l = pass ? imp : gen;
      for (guint i = 0; i < l->len; i++)
        {
          int num = g_array_index (l, int, i);
          Swipe *s = load_swipe (dir, num);
          Result *r = process_swipe (s, out, algo);
          printf ("%c s%03d  %3u    %3dx%-3d   %d\n", pass ? 'I' : 'G', num, s->raw->len,
                  r->img ? r->img->width : 0, r->img ? r->img->height : 0, r->nminutiae);
          g_ptr_array_add (pass ? ir : gr, r);
        }
    }

  int ng = 0, ngpass = 0, sumg = 0, ni = 0, nipass = 0, maxi = 0;

  printf ("\ngenuine pair scores (threshold %d):\n", BOZORTH3_DEFAULT_THRESHOLD);
  for (guint a = 0; a < gr->len; a++)
    for (guint b = 0; b < gr->len; b++)
      {
        if (a == b)
          continue;
        int sc = score (gr->pdata[a], gr->pdata[b]);
        /* count each ordered pair; bozorth is nearly symmetric */
        if (a < b)
          {
            ng++;
            sumg += sc;
            if (sc >= BOZORTH3_DEFAULT_THRESHOLD)
              ngpass++;
            printf ("  s%03d-s%03d: %d\n", ((Result *) gr->pdata[a])->num,
                    ((Result *) gr->pdata[b])->num, sc);
          }
      }
  printf ("\nimpostor vs genuine scores:\n");
  for (guint a = 0; a < ir->len; a++)
    for (guint b = 0; b < gr->len; b++)
      {
        int sc = score (ir->pdata[a], gr->pdata[b]);
        ni++;
        if (sc >= BOZORTH3_DEFAULT_THRESHOLD)
          nipass++;
        if (sc > maxi)
          maxi = sc;
      }
  printf ("  (%d pairs) max impostor score %d\n", ni, maxi);
  const char *gal = g_getenv ("GALLERY");

  if (gal)
    {
      GArray *gl = parse_list (gal);
      int gacc = 0, gn = 0, iacc = 0, in_ = 0;

      printf ("\nENROLL-EMU (gallery %s, driver threshold 24):\n", gal);
      for (guint pass = 0; pass < 2; pass++)
        {
          GPtrArray *probes = pass ? ir : gr;

          for (guint a = 0; a < probes->len; a++)
            {
              Result *pr = probes->pdata[a];
              int best = 0, in_gal = 0;

              for (guint g = 0; g < gl->len; g++)
                {
                  int gnum = g_array_index (gl, int, g);

                  if (gnum == pr->num)
                    in_gal = 1;
                }
              if (in_gal)
                continue;
              for (guint g = 0; g < gr->len; g++)
                {
                  Result *gg = gr->pdata[g];
                  gboolean ing = FALSE;

                  for (guint k = 0; k < gl->len; k++)
                    if (g_array_index (gl, int, k) == gg->num)
                      ing = TRUE;
                  if (ing)
                    {
                      int sc2 = score (pr, gg);
                      if (sc2 > best)
                        best = sc2;
                    }
                }
              printf ("  %s s%03d best=%d %s\n", pass ? "impostor" : "genuine ", pr->num, best,
                      best >= 24 ? "ACCEPT" : "reject");
              if (pass) { in_++; iacc += best >= 24; }
              else { gn++; gacc += best >= 24; }
            }
        }
      printf ("EMU genuine accepted %d/%d   impostor accepted %d/%d\n", gacc, gn, iacc, in_);
    }
  printf ("\nSUMMARY algo=%s  genuine pairs >=thr: %d/%d  mean genuine score %.1f  impostor >=thr: %d/%d  max impostor %d\n",
          algo, ngpass, ng, ng ? (double) sumg / ng : 0.0, nipass, ni, maxi);
  return 0;
}
