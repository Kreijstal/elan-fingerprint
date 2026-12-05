# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 elan-fingerprint contributors
#
"""NBIS-free check: max masked ZNCC between stitched images over rotation+shift (numpy+pygame only)."""
import os, sys
os.environ["SDL_VIDEODRIVER"] = "dummy"
import numpy as np
import pygame
pygame.init()
d = sys.argv[1]; gen=[int(x) for x in sys.argv[2].split(",")]; imp=[int(x) for x in sys.argv[3].split(",")]

def load(n):
    b=open(f"{d}/swipe{n:03d}.pgm","rb").read(); p=b.split(b"\n",3); w,h=map(int,p[1].split())
    a=np.frombuffer(p[3][:w*h],dtype=np.uint8).reshape(h,w).astype(np.float32)
    m=(a<250).astype(np.float32); return (a-128)*m, m

def rot(a, ang):
    s=pygame.surfarray.make_surface(np.stack([np.clip(a+128,0,255).astype(np.uint8).T]*3,axis=-1))
    r=pygame.transform.rotate(s,ang); arr=pygame.surfarray.array3d(r)[:,:,0].T.astype(np.float32)
    return arr

def xcorr(x, y, shape):
    X=np.fft.rfft2(x, shape); Y=np.fft.rfft2(y[::-1,::-1], shape)
    return np.fft.irfft2(X*Y, shape)

def zncc(a, ma, b, mb, minov):
    sh=(a.shape[0]+b.shape[0], a.shape[1]+b.shape[1])
    sh=(int(2**np.ceil(np.log2(sh[0]))), int(2**np.ceil(np.log2(sh[1]))))
    n=xcorr(ma,mb,sh); sa=xcorr(a,mb,sh); sb=xcorr(ma,b,sh); sab=xcorr(a,b,sh)
    saa=xcorr(a*a,mb,sh); sbb=xcorr(ma,b*b,sh); nn=np.maximum(n,1)
    num=sab-sa*sb/nn
    den=np.sqrt(np.maximum(saa-sa*sa/nn,1e-3)*np.maximum(sbb-sb*sb/nn,1e-3))
    r=num/den; r[n<minov]=-1
    i=np.unravel_index(r.argmax(), r.shape); return r[i], n[i]

def best(p, q, minov=1500):
    a, ma = p; bb, bo = -1, 0
    for ang in range(-30, 31, 4):
        b = rot(q[0], ang); mb = (rot(q[1]*255-128+128, ang) > 127).astype(np.float32)
        b = (b-128)*mb
        c, o = zncc(a, ma, b, mb, minov)
        if c > bb: bb, bo = c, o
    return bb, bo

imgs = {n: load(n) for n in gen+imp}
gs=[]; print("genuine pairs (best ZNCC, overlap px):")
for i,x in enumerate(gen):
    for y in gen[i+1:]:
        c,o=best(imgs[x],imgs[y]); gs.append(c); print(f"  s{x:03d}-s{y:03d}: {c:.2f} ({o:.0f})")
is_=[]
for x in imp:
    for y in gen:
        c,o=best(imgs[x],imgs[y]); is_.append(c)
print(f"genuine  mean {np.mean(gs):.2f} median {np.median(gs):.2f} p90 {np.percentile(gs,90):.2f}")
print(f"impostor mean {np.mean(is_):.2f} median {np.median(is_):.2f} p90 {np.percentile(is_,90):.2f} max {np.max(is_):.2f}")
