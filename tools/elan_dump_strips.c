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
process (const char *dir, const char *pfx, const char *dump_name)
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
  {
    g_autofree char *fn = g_strdup_printf ("%s/%s.pgm", g_getenv ("DUMP_OUT"), dump_name);
    FILE *f = fopen (fn, "wb");
    fprintf (f, "P5\n%d %d\n255\n", img->width, img->height);
    fwrite (img->data, 1, (gsize) img->width * img->height, f);
    fclose (f);
  }
  g_object_unref (img);
out:
  g_ptr_array_free (raw, TRUE);
  return s;
}


int
main (int argc, char **argv)
{
  /* usage: elan-dump-strips <outdir> <frames-dir>... ; writes <outdir>/g<session#>_sNNN.pgm for strips passing the driver size gates */
  g_setenv ("DUMP_OUT", argv[1], TRUE);
  for (int si = 2; si < argc; si++)
    {
      GPtrArray *names = list_swipes (argv[si]);
      for (guint i = 0; i < names->len; i++)
        {
          g_autofree char *nm = g_strdup_printf ("S%d_%s", si - 2, (char *) names->pdata[i]);
          process (argv[si], names->pdata[i], nm);
        }
    }
  return 0;
}
