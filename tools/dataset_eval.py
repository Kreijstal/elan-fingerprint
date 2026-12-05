#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 elan-fingerprint contributors
#
"""Evaluate SIFT+RANSAC matching on the collected dataset.

  dataset_eval.py <dataset-dir> [--up 2] [--ratio 0.8] ... [--gallery 5] [--draws 200]

Dataset layout: <dataset-dir>/elan-session-*/{label.txt,strips/swipeNNN.pgm}
The session whose label starts with the first label word of --genuine-label
(default "RIGHT INDEX") is the genuine finger; every other session is impostor.
"""
import argparse
import glob
import itertools
import os
import random
import sys
import numpy as np
import cv2

ap = argparse.ArgumentParser()
ap.add_argument("dataset")
ap.add_argument("--genuine-label", default="RIGHT INDEX")
ap.add_argument("--up", type=float, default=2.0)
ap.add_argument("--ct", type=float, default=0.005)
ap.add_argument("--et", type=float, default=15)
ap.add_argument("--erode", type=int, default=0)
ap.add_argument("--clahe", type=int, default=0)
ap.add_argument("--ratio", type=float, default=0.85)
ap.add_argument("--rthr", type=float, default=7.5)
ap.add_argument("--smin", type=float, default=0.85)
ap.add_argument("--smax", type=float, default=1.18)
ap.add_argument("--maxrot", type=float, default=35)
ap.add_argument("--minh", type=int, default=80, help="min strip height (px) to use")
ap.add_argument("--minw", type=int, default=60)
ap.add_argument("--gallery", type=int, default=5)
ap.add_argument("--draws", type=int, default=300)
ap.add_argument("--quiet", action="store_true")
ap.add_argument("--engine", default="cv", choices=["cv", "c"])
ap.add_argument("--postol", type=float, default=3.0)
ap.add_argument("--angtol", type=float, default=0.6)
ap.add_argument("--maxrotdeg", type=float, default=40)
a = ap.parse_args()

# ---- load images ---------------------------------------------------------
items = []   # (id, finger_label, path)
for s in sorted(glob.glob(os.path.join(a.dataset, "elan-session-*"))):
    lab = open(os.path.join(s, "label.txt")).read().strip() if os.path.exists(os.path.join(s, "label.txt")) else s
    for f in sorted(g for g in glob.glob(os.path.join(s, "strips", "swipe*.pgm")) if not g.endswith(".bin.pgm")):
        img = cv2.imread(f, cv2.IMREAD_GRAYSCALE)
        if img is None or img.shape[0] < a.minh or img.shape[1] < a.minw:
            continue
        items.append((len(items), lab, f))
genuine = [i for i, lab, _ in items if lab.startswith(a.genuine_label)]
impostor = [i for i, lab, _ in items if not lab.startswith(a.genuine_label)]
if not a.quiet:
    print(f"{len(genuine)} genuine strips, {len(impostor)} impostor strips "
          f"({sorted(set(l for _, l, _ in items if not l.startswith(a.genuine_label)))})")

sift = cv2.SIFT_create(contrastThreshold=a.ct, edgeThreshold=a.et)
F = {}
CS = {}
if a.engine == "c":
    import subprocess, tempfile
    here = os.path.dirname(os.path.abspath(__file__))
    with tempfile.NamedTemporaryFile("w", suffix=".txt", delete=False) as lf:
        lf.write("\n".join(f for _, _, f in items) + "\n")
    env = dict(os.environ, ELAN_RATIO=str(a.ratio), ELAN_POSTOL=str(a.postol),
               ELAN_ANGTOL=str(a.angtol), ELAN_MAXROT=str(a.maxrotdeg))
    out = subprocess.run([os.path.join(here, "..", "build", "tests", "elan-sift-eval"), lf.name],
                         capture_output=True, text=True, env=env)
    for line in out.stdout.splitlines():
        i, j, v = map(int, line.split())
        CS[(i, j)] = v
    if not a.quiet:
        print("C engine keypoints:", out.stderr.strip()[:200])
for i, lab, f in (items if a.engine == "cv" else []):
    img = cv2.imread(f, cv2.IMREAD_GRAYSCALE)
    mask = (img < 250).astype(np.uint8) * 255
    if a.erode:
        mask = cv2.erode(mask, np.ones((a.erode, a.erode), np.uint8))
    if a.clahe:
        img = cv2.createCLAHE(clipLimit=2.0, tileGridSize=(4, 4)).apply(img)
    if a.up != 1:
        img = cv2.resize(img, None, fx=a.up, fy=a.up, interpolation=cv2.INTER_CUBIC)
        mask = cv2.resize(mask, None, fx=a.up, fy=a.up, interpolation=cv2.INTER_NEAREST)
    F[i] = sift.detectAndCompute(img, mask)

bf = cv2.BFMatcher()


def score(i, j):
    if a.engine == "c":
        return CS.get((i, j), 0)
    kp1, d1 = F[i]
    kp2, d2 = F[j]
    if d1 is None or d2 is None or len(kp1) < 4 or len(kp2) < 4:
        return 0
    m = bf.knnMatch(d1, d2, k=2)
    good = [x[0] for x in m if len(x) == 2 and x[0].distance < a.ratio * x[1].distance]
    if len(good) < 4:
        return 0
    p1 = np.float32([kp1[g.queryIdx].pt for g in good])
    p2 = np.float32([kp2[g.trainIdx].pt for g in good])
    M, inl = cv2.estimateAffinePartial2D(p1, p2, method=cv2.RANSAC, ransacReprojThreshold=a.rthr,
                                         maxIters=2000, confidence=0.99)
    if M is None:
        return 0
    s = np.hypot(M[0, 0], M[1, 0])
    rot = abs(np.degrees(np.arctan2(M[1, 0], M[0, 0])))
    if not (a.smin < s < a.smax) or rot > a.maxrot:
        return 0
    return int(inl.sum())


# ---- score matrix (only the pairs we need) -------------------------------
S = {}


def sc(i, j):
    k = (min(i, j), max(i, j))
    if k not in S:
        S[k] = score(*k)
    return S[k]


# genuine-genuine and genuine-impostor pairs (impostor-impostor not needed:
# the device only ever compares a probe against the enrolled gallery)
random.seed(1)
tprs, nthr = [], []
for _ in range(a.draws):
    gal = random.sample(genuine, a.gallery)
    gp = [g for g in genuine if g not in gal]
    gs = [max(sc(p, g) for g in gal) for p in gp]
    is_ = [max(sc(p, g) for g in gal) for p in impostor]
    thr = max(is_) + 1 if is_ else 1
    tprs.append(np.mean([x >= thr for x in gs]))
    nthr.append(thr)

pairs_g = [sc(x, y) for x, y in itertools.combinations(genuine, 2)]
pairs_i = [sc(x, y) for x in genuine for y in impostor]
allscores = pairs_g + pairs_i
print(f"genuine pairs n={len(pairs_g)} median {np.median(pairs_g):.0f} p75 {np.percentile(pairs_g, 75):.0f}"
      f" | impostor pairs n={len(pairs_i)} max {max(pairs_i)} p99 {np.percentile(pairs_i, 99):.0f} p99.9 {np.percentile(pairs_i, 99.9):.0f}")
print(f"gallery={a.gallery}: TPR at zero-false-accept threshold  mean {np.mean(tprs):.2f}  "
      f"(thr median {np.median(nthr):.0f}, max {max(nthr)})")
for t in (4, 5, 6, 8, 10, 12, 15):
    g = np.mean([any(sc(p, q) >= t for q in random.sample(genuine, a.gallery) if q != p) for p in genuine])
    fa = np.mean([max(sc(p, q) for q in random.sample(genuine, a.gallery)) >= t for p in impostor]) if impostor else 0
    print(f"   thr {t:2d}: genuine accept {g:.2f}   impostor accept {fa:.3f}")
