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

/* elan_sift_eval <list.txt> : list of PGM paths (one per line); prints "i j score" for all i<j.
 * Parameters via env: ELAN_RATIO ELAN_POSTOL ELAN_ANGTOL ELAN_MAXROT (deg) */
#include <glib.h>
#include <stdio.h>
#include <stdlib.h>
#include "elan_sift.h"

static ElanSift *
load (const char *path, int *kpn)
{
  g_autofree char *buf = NULL;
  gsize len;

  if (!g_file_get_contents (path, &buf, &len, NULL))
    return NULL;
  int w, h, off = 0;

  if (sscanf (buf, "P5\n%d %d\n255\n%n", &w, &h, &off) < 2)
    return NULL;
  ElanSift *s = elan_sift_extract ((guint8 *) buf + off, w, h);

  *kpn = s->n;
  return s;
}

int
main (int argc, char **argv)
{
  g_autofree char *txt = NULL;
  ElanSiftParams p;

  elan_sift_params_default (&p);
  if (g_getenv ("ELAN_RATIO")) p.dist_ratio = atof (g_getenv ("ELAN_RATIO"));
  if (g_getenv ("ELAN_POSTOL")) p.pos_tol = atof (g_getenv ("ELAN_POSTOL"));
  if (g_getenv ("ELAN_ANGTOL")) p.ang_tol = atof (g_getenv ("ELAN_ANGTOL"));
  if (g_getenv ("ELAN_MAXROT")) p.max_rot = atof (g_getenv ("ELAN_MAXROT")) * G_PI / 180.0;
  if (argc < 2 || !g_file_get_contents (argv[1], &txt, NULL, NULL))
    return 2;
  char **lines = g_strsplit (txt, "\n", -1);
  GPtrArray *S = g_ptr_array_new ();

  for (int i = 0; lines[i]; i++)
    if (*lines[i])
      {
        int kn = 0;
        ElanSift *s = load (lines[i], &kn);

        g_ptr_array_add (S, s);
        fprintf (stderr, "%d:%d ", i, kn);
      }
  fprintf (stderr, "\n");
  for (guint i = 0; i < S->len; i++)
    for (guint j = i + 1; j < S->len; j++)
      printf ("%u %u %d\n", i, j, elan_sift_match (S->pdata[i], S->pdata[j], &p));
  return 0;
}
