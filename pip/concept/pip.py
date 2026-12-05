import math, numpy as np, sys
from manifold3d import Manifold, CrossSection, set_circular_segments
from PIL import Image, ImageDraw, ImageFont
set_circular_segments(48)
def U(ps):
    m=ps[0]
    for p in ps[1:]: m=m+p
    return m
def rbox(w,d,h,r):  # fully rounded box centred at origin
    pts=[Manifold.sphere(r,24).translate([sx*(w/2-r),sy*(d/2-r),sz*(h/2-r)]) for sx in (-1,1) for sy in (-1,1) for sz in (-1,1)]
    return Manifold.batch_hull(pts)
def cylx(r,w):  # cylinder along x, centred
    return Manifold.cylinder(w,r,r,48).rotate([0,90,0]).translate([-w/2,0,0])
def robot(s):
    """s: dict of sizes. returns list of (manifold,color)"""
    W,D,H,wr,ww,nk,hw,hd,hh = s["W"],s["D"],s["H"],s["wr"],s["ww"],s["neck"],s["hw"],s["hd"],s["hh"]
    parts=[]
    zb=wr*0.35
    body=rbox(W-2*ww-1,D,H,min(W,H)*0.28).translate([0,0,zb+H/2])
    parts.append((body,"#eceae6"))
    for sx in (-1,1):
        tire=cylx(wr,ww).translate([sx*(W/2-ww/2),0,wr])
        hub=cylx(wr*0.55,ww+0.6).translate([sx*(W/2-ww/2),0,wr])
        parts+= [(tire,"#2b2e33"),(hub,"#e8602c")]
    # edge sensors
    for sx in (-1,1):
        parts.append((Manifold.cube([W*0.12,1.2,H*0.12]).translate([sx*W*0.22-W*0.06,-D/2-0.4,zb+H*0.12]),"#15171a"))
    # neck
    top=zb+H
    ny=D*0.22
    neck=rbox(nk[0],nk[1],nk[2],min(nk[0],nk[1])*0.45).translate([0,ny,top+nk[2]/2-1])
    parts.append((neck,"#d9d6cf"))
    jz=top+nk[2]-1
    parts.append((cylx(nk[1]*0.55,nk[0]+3).translate([0,ny,jz]),"#e8602c"))
    # head (tilted up 12 deg around joint)
    head=[]
    hcz=hh/2-hh*0.15
    head.append((rbox(hw,hd,hh,min(hw,hh)*0.3).translate([0,-hd*0.25,hcz]),"#f4f2ee"))
    fy=-hd*0.25-hd/2-0.3
    head.append((Manifold.cube([hw*0.78,1.0,hh*0.36]).translate([-hw*0.39,fy,hcz+hh*0.02]),"#0d0f12"))
    for sx in (-1,1):
        head.append((Manifold.cube([hw*0.13,1.2,hh*0.2]).translate([sx*hw*0.17-hw*0.065,fy-0.3,hcz+hh*0.09]),"#7ff0ff"))
    lens_r=hw*0.11
    head.append((Manifold.cylinder(1.6,lens_r*1.5,lens_r*1.5,48).rotate([90,0,0]).translate([0,fy+0.6,hcz-hh*0.24]),"#1c1f24"))
    head.append((Manifold.cylinder(2.0,lens_r,lens_r,48).rotate([90,0,0]).translate([0,fy+0.4,hcz-hh*0.24]),"#2f5f9e"))
    if s.get("grille"):
        for r in range(3):
            for c in range(3):
                head.append((Manifold.sphere(0.6,8).translate([hw/2+0.1,-hd*0.25-2+c*2,hcz-2+r*2]),"#2b2e33"))
    tilt=s.get("tilt",-12)
    for m,c in head:
        parts.append((m.rotate([tilt,0,0]).translate([0,ny,jz]),c))
    return parts, jz+hh
mini=dict(W=40,D=38,H=17,wr=10,ww=4,neck=(8,6,14),hw=26,hd=20,hh=22)
big=dict(W=56,D=52,H=22,wr=15,ww=6,neck=(10,8,18),hw=34,hd=26,hh=28,grille=True)
pm,hm=robot(mini); pb,hb=robot(big)
print("heights mini %.1f big %.1f"%(hm,hb))
def quarter(x,y): return (Manifold.cylinder(1.75,12.13,12.13,64).translate([x,y,0]),"#c9ccd1")
scene=[(m.translate([-45,0,0]),c) for m,c in pm]+[(m.translate([45,0,0]),c) for m,c in pb]+[quarter(-45,-48),quarter(45,-62)]
scene.append((Manifold.cube([240,170,0.5]).translate([-120,-95,-0.5]),"#d8d4cc"))
sys.path.insert(0,sys.argv[1])
from render3d import render
OUT=sys.argv[2]
imgs=[]
for az,el in ((-28,20),(0,4)):
    im,_=render(scene,az,el,W=1400,H=820)
    imgs.append(Image.fromarray((im*255).astype(np.uint8)))
font=lambda sz,b=False: ImageFont.truetype(sys.argv[3]+"/Inter.ttf",sz)
for idx,im in enumerate(imgs):
    d=ImageDraw.Draw(im)
    f=font(34); g=font(24)
    d.text((370,40),"Mini Pip",font=f,fill=(24,26,30),anchor="mm"); d.text((370,80),"4 \u00d7 3.8 \u00d7 %.1f cm"%(hm/10),font=g,fill=(95,100,108),anchor="mm")
    d.text((1030,40),"Pip",font=f,fill=(24,26,30),anchor="mm"); d.text((1030,80),"5.6 \u00d7 5.2 \u00d7 %.1f cm"%(hb/10),font=g,fill=(95,100,108),anchor="mm")
    d.text((700,790),"Coins are US quarters (24 mm) for scale",font=g,fill=(110,114,120),anchor="mm")
    im.save(OUT+"_%d.png"%idx)
print("saved")
