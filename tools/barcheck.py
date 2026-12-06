import numpy as np, sys, colorsys
R=[1,1,0,0,1,1,0,0];G=[1,1,1,1,0,0,0,0];B=[1,0,1,0,1,0,1,0]
names=['white','yellow','cyan','green','magenta','red','blue','black']
ref=np.array([[.75*R[i],.75*G[i],.75*B[i]] for i in range(8)])*255
def frames(fn):
    d=np.fromfile(fn,np.uint8); o=0
    while o+16<=len(d):
        m,w,h,seq=np.frombuffer(d[o:o+16].tobytes(),'<u4'); n=int(w*h*4)
        yield np.frombuffer(d[o+16:o+16+n].tobytes(),np.uint8).reshape(h,w,4)[:,:,:3].astype(float); o+=16+n
def yuv(c):
    r,g,b=c[...,0],c[...,1],c[...,2]; y=.299*r+.587*g+.114*b
    return y,.492*(b-y),.877*(r-y)
fs=list(frames(sys.argv[1]))[10:]
h,w,_=fs[0].shape
prof=np.mean([f[h//2] for f in fs],0)
# bar edges: find the 8 bars from the row profile (largest colour changes)
d=np.abs(np.diff(prof,axis=0)).sum(1); idx=np.argsort(d)[::-1]
edges=[]
for i in idx:
    if all(abs(i-e)>30 for e in edges): edges.append(i)
    if len(edges)==8: break
edges=sorted(edges)   # picture start + 7 bar boundaries
bounds=edges+[edges[-1]+(edges[-1]-edges[0])//7]
print('bar edges', bounds)
rows=slice(int(h*.1),int(h*.9))
a,b=bounds[0],bounds[1]; m=(b-a)//5
wm=np.mean([f[rows,a+m:b-m].mean((0,1)) for f in fs],0); a,b=bounds[7],bounds[8]; bm=np.mean([f[rows,a+m:b-m].mean((0,1)) for f in fs],0)
gain=(wm.mean()-bm.mean())/191.25; print('luma gain %.2f (75%% white %.0f, black %.0f)'%(gain,wm.mean(),bm.mean()))
worst_line=0; hue_err=[]; sat_ratio=[]
for i in range(8):
    a,b=bounds[i],bounds[i+1]; m=(b-a)//5
    sl=np.array([f[rows,a+m:b-m].mean(1) for f in fs])   # per frame, per line mean RGB
    mean=sl.reshape(-1,3).mean(0)
    _,u,v=yuv(mean); _,ur,vr=yuv(ref[i])
    y,_,_=yuv(mean); yr,_,_=yuv(ref[i])
    line=''
    if i not in (0,7):
        he=np.degrees(np.angle(complex(u,v)/complex(ur,vr))); sr=abs(complex(u,v))/abs(complex(ur,vr))/gain
        hue_err.append(he); sat_ratio.append(sr)
        _,lu,lv=yuv(sl.reshape(-1,3)); lh=np.degrees(np.angle((lu+1j*lv)/complex(ur,vr)))
        worst_line=max(worst_line,np.abs(lh).max())
        line='hue err %+5.1f deg  sat %.2f  per-line hue p99 %.1f max %.1f deg'%(he,sr,np.percentile(np.abs(lh),99),np.abs(lh).max())
    else:
        _,lu,lv=yuv(sl.reshape(-1,3)); line='chroma residue %.1f (of ~%.0f for colours)'%(np.hypot(u,v),abs(complex(*yuv(ref[1])[1:])))
    print('%-8s ref %3.0f %3.0f %3.0f  got %3.0f %3.0f %3.0f  luma %3.0f/%3.0f  %s'%(names[i],*ref[i],*mean,y,yr,line))
print('mean |hue err| %.1f deg, sat ratio %.2f..%.2f, worst single line %.1f deg'%(np.mean(np.abs(hue_err)),min(sat_ratio),max(sat_ratio),worst_line))
