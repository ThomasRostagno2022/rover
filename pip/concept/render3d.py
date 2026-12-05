import math, numpy as np
from matplotlib import colors as mc
def tris(m):
    me=m.to_mesh(); v=np.asarray(me.vert_properties)[:,:3]; t=np.asarray(me.tri_verts); return v[t]
def render(parts, az, el, W=900, H=600, margin=0.88, bg=(0.97,0.97,0.96)):
    a,e=math.radians(az),math.radians(el)
    fwd=np.array([math.cos(e)*math.sin(a), math.cos(e)*math.cos(a), -math.sin(e)])
    right=np.cross(fwd,[0,0,1]); right/=np.linalg.norm(right); up=np.cross(right,fwd)
    T=[];Cc=[]
    for m,col in parts:
        t=tris(m); T.append(t); Cc.append(np.repeat([mc.to_rgb(col)],len(t),0))
    T=np.vstack(T); C=np.vstack(Cc)
    P=np.stack([T@right,T@up,T@fwd],-1)
    lo=P[...,:2].reshape(-1,2).min(0); hi=P[...,:2].reshape(-1,2).max(0)
    s=margin*min(W/(hi-lo)[0],H/(hi-lo)[1]); ctr=(lo+hi)/2
    X=(P[...,0]-ctr[0])*s+W/2; Y=H/2-(P[...,1]-ctr[1])*s; Z=P[...,2]
    n=np.cross(T[:,1]-T[:,0],T[:,2]-T[:,0]); n/=np.linalg.norm(n,axis=1,keepdims=True)+1e-12
    L=np.array([-0.45,-0.6,0.75]); L/=np.linalg.norm(L)
    L2=np.array([0.6,0.3,0.4]); L2/=np.linalg.norm(L2)
    sh=0.42+0.5*np.clip(n@L,0,1)+0.18*np.clip(n@L2,0,1)
    img=np.ones((H,W,3))*np.array(bg); zb=np.full((H,W),np.inf)
    for i in range(len(T)):
        x,y,z=X[i],Y[i],Z[i]
        x0,x1=int(max(0,np.floor(x.min()))),int(min(W-1,np.ceil(x.max()))); y0,y1=int(max(0,np.floor(y.min()))),int(min(H-1,np.ceil(y.max())))
        if x1<x0 or y1<y0: continue
        xs,ys=np.meshgrid(np.arange(x0,x1+1)+0.5,np.arange(y0,y1+1)+0.5)
        d=(y[1]-y[2])*(x[0]-x[2])+(x[2]-x[1])*(y[0]-y[2])
        if abs(d)<1e-9: continue
        w0=((y[1]-y[2])*(xs-x[2])+(x[2]-x[1])*(ys-y[2]))/d; w1=((y[2]-y[0])*(xs-x[2])+(x[0]-x[2])*(ys-y[2]))/d; w2=1-w0-w1
        msk=(w0>=-1e-6)&(w1>=-1e-6)&(w2>=-1e-6)
        if not msk.any(): continue
        zz=w0*z[0]+w1*z[1]+w2*z[2]
        sub=zb[y0:y1+1,x0:x1+1]; upd=msk&(zz<sub)
        sub[upd]=zz[upd]; img[y0:y1+1,x0:x1+1][upd]=np.clip(C[i]*sh[i],0,1)
    return np.clip(img,0,1), (ctr, s, right, up)
