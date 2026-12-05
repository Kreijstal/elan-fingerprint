# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 elan-fingerprint contributors
#
import os, sys, glob
os.environ["SDL_VIDEODRIVER"]="dummy"
import pygame
pygame.init()
d, out, nums = sys.argv[1], sys.argv[2], [int(x) for x in sys.argv[3].split(",")]
sc = float(sys.argv[4]) if len(sys.argv) > 4 else 2
imgs=[]
for n in nums:
    f=f"{d}/swipe{n:03d}.pgm"
    if not os.path.exists(f): continue
    b=open(f,"rb").read(); p=b.split(b"\n",3); w,h=map(int,p[1].split()); px=p[3][:w*h]
    imgs.append(pygame.transform.scale(pygame.image.frombuffer(bytes(x for v in px for x in (v,v,v)),(w,h),"RGB"),(int(w*sc),int(h*sc))))
W=sum(i.get_width()+8 for i in imgs); H=max(i.get_height() for i in imgs)
s=pygame.Surface((W,H)); s.fill((60,0,60)); x=0
for i in imgs: s.blit(i,(x,0)); x+=i.get_width()+8
pygame.image.save(s,out)
