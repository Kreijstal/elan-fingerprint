# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 elan-fingerprint contributors
#
import os, sys
os.environ["SDL_VIDEODRIVER"]="dummy"
import pygame; pygame.init()
d, out, nums, sc = sys.argv[1], sys.argv[2], [int(x) for x in sys.argv[3].split(",")], int(sys.argv[4])
surfs=[]
for n in nums:
    b=open(f"{d}/swipe{n:03d}.pgm","rb").read(); p=b.split(b"\n",3); w,h=map(int,p[1].split()); px=p[3][:w*h]
    s=pygame.image.frombuffer(bytes(x for v in px for x in (v,v,v)),(w,h),"RGB")
    s=pygame.transform.scale(s,(w*sc,h*sc))
    for l in open(f"{d}/swipe{n:03d}.min"):
        x,y,t,r=l.split(); col=(255,0,0) if t=="0" else (0,90,255)   # 0=ending,1=bifurcation
        pygame.draw.circle(s,col,(int(x)*sc,int(y)*sc),6,2)
    surfs.append(s)
W=sum(s.get_width()+8 for s in surfs); H=max(s.get_height() for s in surfs)
o=pygame.Surface((W,H)); o.fill((60,0,60)); x=0
for s in surfs: o.blit(s,(x,0)); x+=s.get_width()+8
pygame.image.save(o,out)
