#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 elan-fingerprint contributors
#
"""Parameter sweep for SIFT+RANSAC matching of stitched strips, scored like the
device: a probe is compared with every enrolled swipe and takes the max score.

usage: sift_sweep.py <dir> <gallery,list> <genuine-probes,list> <impostor-probes,list>
"""
import sys
import itertools
import numpy as np
import cv2

d = sys.argv[1]
GAL = [int(x) for x in sys.argv[2].split(",")]
GEN = [int(x) for x in sys.argv[3].split(",")]
IMP = [int(x) for x in sys.argv[4].split(",")]
ALL = GAL + GEN + IMP


def load(n, erode):
    img = cv2.imread(f"{d}/swipe{n:03d}.pgm", cv2.IMREAD_GRAYSCALE)
    mask = (img < 250).astype(np.uint8) * 255
    if erode:
        mask = cv2.erode(mask, np.ones((erode, erode), np.uint8))
    return img, mask


def extract(up, ct, et, erode, clahe):
    sift = cv2.SIFT_create(contrastThreshold=ct, edgeThreshold=et)
    out = {}
    for n in ALL:
        img, mask = load(n, erode)
        if clahe:
            img = cv2.createCLAHE(clipLimit=2.0, tileGridSize=(4, 4)).apply(img)
        if up != 1:
            img = cv2.resize(img, None, fx=up, fy=up, interpolation=cv2.INTER_CUBIC)
            mask = cv2.resize(mask, None, fx=up, fy=up, interpolation=cv2.INTER_NEAREST)
        out[n] = sift.detectAndCompute(img, mask)
    return out


def score(F, a, b, ratio, rthr, smin, smax, maxrot):
    kp1, d1 = F[a]
    kp2, d2 = F[b]
    if d1 is None or d2 is None or len(kp1) < 4 or len(kp2) < 4:
        return 0
    m = cv2.BFMatcher().knnMatch(d1, d2, k=2)
    good = [x[0] for x in m if len(x) == 2 and x[0].distance < ratio * x[1].distance]
    if len(good) < 4:
        return 0
    p1 = np.float32([kp1[g.queryIdx].pt for g in good])
    p2 = np.float32([kp2[g.trainIdx].pt for g in good])
    M, inl = cv2.estimateAffinePartial2D(p1, p2, method=cv2.RANSAC, ransacReprojThreshold=rthr,
                                         maxIters=2000, confidence=0.99)
    if M is None:
        return 0
    s = np.hypot(M[0, 0], M[1, 0])
    rot = abs(np.degrees(np.arctan2(M[1, 0], M[0, 0])))
    if not (smin < s < smax) or rot > maxrot:
        return 0
    return int(inl.sum())


def run(up, ct, et, erode, clahe, ratio, rthr, smin, smax, maxrot):
    F = extract(up, ct, et, erode, clahe)
    gal = lambda p: max(score(F, p, g, ratio, rthr, smin, smax, maxrot) for g in GAL if g != p)
    gs = [gal(p) for p in GEN]
    is_ = [gal(p) for p in IMP]
    # threshold = smallest t giving zero impostor accepts, i.e. max impostor + 1
    t = max(is_) + 1 if is_ else 1
    tpr = sum(x >= t for x in gs) / len(gs)
    return tpr, t, gs, is_


if __name__ == "__main__":
    print("up ct    et erode clahe ratio rthr smin smax maxrot | TPR@0FPR thr | genuine / impostor max scores")
    configs = []
    for up in (1, 2, 3):
        for ct in (0.02, 0.005):
            for erode in (0, 7):
                for clahe in (0, 1):
                    for ratio in (0.75, 0.85):
                        for rthr in (3.0, 5.0):
                            configs.append((up, ct, 15, erode, clahe, ratio, rthr * max(1, up / 2), 0.85, 1.18, 35))
    res = []
    for c in configs:
        tpr, t, gs, is_ = run(*c)
        res.append((tpr, -t, c, gs, is_))
        print(*c, "|", f"{tpr:.2f}", t, "|", gs, max(is_) if is_ else 0, flush=True)
    res.sort(key=lambda r: (r[0], r[1]), reverse=True)
    print("\nTOP 5")
    for tpr, nt, c, gs, is_ in res[:5]:
        print(f"TPR {tpr:.2f} thr {-nt}  cfg {c}")
