#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 elan-fingerprint contributors
#
"""Evaluate SIFT+RANSAC matching on stitched ELAN strips (NBIS-free).

usage: sift_eval.py <dir-with-swipeNNN.pgm> <genuine,list> <impostor,list> [upscale]
Prints genuine/impostor score distributions, AUC and best-threshold accuracy.
"""
import sys
import itertools
import numpy as np
import cv2

d = sys.argv[1]
gen = [int(x) for x in sys.argv[2].split(",")]
imp = [int(x) for x in sys.argv[3].split(",")] if sys.argv[3] != "-" else []
UP = float(sys.argv[4]) if len(sys.argv) > 4 else 2.0


def load(n):
    img = cv2.imread(f"{d}/swipe{n:03d}.pgm", cv2.IMREAD_GRAYSCALE)
    mask = (img < 250).astype(np.uint8) * 255      # white = no data
    return img, mask


sift = cv2.SIFT_create(contrastThreshold=0.01, edgeThreshold=15)
bf = cv2.BFMatcher()


def feats(n):
    img, mask = load(n)
    # erode mask so edge artifacts don't produce keypoints
    mask = cv2.erode(mask, np.ones((9, 9), np.uint8))
    img = cv2.resize(img, None, fx=UP, fy=UP, interpolation=cv2.INTER_CUBIC)
    mask = cv2.resize(mask, None, fx=UP, fy=UP, interpolation=cv2.INTER_NEAREST)
    kp, des = sift.detectAndCompute(img, mask)
    return kp, des


F = {n: feats(n) for n in gen + imp}


def score(a, b):
    kp1, d1 = F[a]
    kp2, d2 = F[b]
    if d1 is None or d2 is None or len(kp1) < 4 or len(kp2) < 4:
        return 0
    m = bf.knnMatch(d1, d2, k=2)
    good = [x[0] for x in m if len(x) == 2 and x[0].distance < 0.8 * x[1].distance]
    if len(good) < 4:
        return 0
    p1 = np.float32([kp1[g.queryIdx].pt for g in good])
    p2 = np.float32([kp2[g.trainIdx].pt for g in good])
    M, inl = cv2.estimateAffinePartial2D(p1, p2, method=cv2.RANSAC,
                                         ransacReprojThreshold=4.0 * UP / 2)
    if M is None:
        return 0
    # rotation/scale sanity: a fingerprint on the same sensor has scale ~1, small rotation
    s = np.hypot(M[0, 0], M[1, 0])
    if not (0.85 < s < 1.18):
        return 0
    return int(inl.sum())


gs = [score(a, b) for a, b in itertools.combinations(gen, 2)]
is_ = [score(a, b) for a in imp for b in gen]
print("keypoints per image:", {n: len(F[n][0]) for n in gen + imp})
print("genuine scores :", sorted(gs, reverse=True))
print("impostor scores:", sorted(is_, reverse=True))


def auc(g, i):
    if not g or not i:
        return float("nan")
    w = sum((x > y) + 0.5 * (x == y) for x in g for y in i)
    return w / (len(g) * len(i))


print(f"AUC {auc(gs, is_):.3f}   genuine median {np.median(gs):.1f}  impostor max {max(is_) if is_ else 0}")
best = max(((sum(x >= t for x in gs) / len(gs)) - (sum(y >= t for y in is_) / len(is_)) if is_ else 0, t)
           for t in range(1, 40))
print(f"best threshold {best[1]}: TPR-FPR {best[0]:.2f}  "
      f"(TPR {sum(x >= best[1] for x in gs) / len(gs):.2f}, FPR {sum(y >= best[1] for y in is_) / max(1, len(is_)):.2f})")
