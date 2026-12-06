import numpy as np, sys
exec(open(__file__.replace('barlines.py','barcheck.py')).read().split("rows=slice")[0].split("fs=list")[0])
fs=list(frames(sys.argv[1]))[10:]
bounds=[10,97,185,272,360,447,534,622,709]
refc=[None]+[complex(*yuv(ref[i])[1:]) for i in range(1,7)]
bad=0; tot=0; runs=[]
for f in fs:
    lh=[]
    for i in range(1,7):
        a,b=bounds[i],bounds[i+1]; m=(b-a)//5; c=f[40:444,a+m:b-m].mean(1); _,u,v=yuv(c)
        lh.append(np.abs(np.degrees(np.angle((u+1j*v)/refc[i]))))
    e=np.max(lh,0); bad+=(e>10).sum(); tot+=len(e)
print('%s: lines >10 deg hue error: %d of %d (%.3f%%), i.e. %.1f lines per field'%(sys.argv[1],bad,tot,100*bad/tot,bad/len(fs)))
