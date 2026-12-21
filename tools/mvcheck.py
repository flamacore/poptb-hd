# Checks the motion vectors (DLSS, ray tracing history, TAA): warps dumped frame 2298 by frame 2299's vectors and
# compares with 2299. Run in the game folder after a test run that moves the camera, e.g.
#   POPHD_TEST=2300 POPHD_DUMP=2298,2299 POPHD_SPIN=2250:1:24 ... ./D3DPopTB.exe   (yaw step, pivot step per frame)
# Good: "motion" error far below "no motion" and below every flipped variant.
import numpy as np, sys
from PIL import Image
pre = sys.argv[1] if len(sys.argv) > 1 else 'pophd_scene'
a=np.asarray(Image.open(pre+'02298.png').convert('RGB')).astype(np.float32)
b=np.asarray(Image.open(pre+'02299.png').convert('RGB')).astype(np.float32)
H,W,_=b.shape
mv=np.fromfile('pophd_scene02299_motion.raw',dtype=np.float32).reshape(H,W,2)
nz=np.abs(mv).sum(2)>0
print('motion px: mean |mv| %.2f, max %.1f; median x %.2f y %.2f'%(np.abs(mv[nz]).mean(), np.abs(mv).max(), np.median(mv[nz][:,0]), np.median(mv[nz][:,1])))
ys,xs=np.mgrid[0:H,0:W].astype(np.float32)
def warp(img,dx,dy):
    X=np.clip(xs+dx,0,W-1.001); Y=np.clip(ys+dy,0,H-1.001)
    x0=X.astype(int); y0=Y.astype(int); fx=(X-x0)[...,None]; fy=(Y-y0)[...,None]
    return (img[y0,x0]*(1-fx)*(1-fy)+img[y0,x0+1]*fx*(1-fy)+img[y0+1,x0]*(1-fx)*fy+img[y0+1,x0+1]*fx*fy)
m=nz.copy(); m[:, :320]=False; m[:300]=False; m[-40:]=False; m[:, -40:]=False  # the land (no sky, no panel)
for name,dx,dy in [('no motion',0,0),('motion',mv[...,0],mv[...,1]),('negated',-mv[...,0],-mv[...,1]),('y flipped',mv[...,0],-mv[...,1]),('x flipped',-mv[...,0],mv[...,1])]:
    e=np.abs(warp(a,dx,dy)-b).mean(2)[m]
    print('%-10s mean abs err %.2f'%(name,e.mean()))
