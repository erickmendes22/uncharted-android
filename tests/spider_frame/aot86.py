"""Matched synthetic frames. Imports are load scenarios, not counts of known
mutex pairs. Fit independent work once on .85 and freeze both inputs."""
import subprocess,statistics as st,sys
def run(v,d,j,k,n,b):
    row=subprocess.check_output([sys.argv[1]+'/'+v,str(d),str(j),str(k),str(n),str(b)],text=True,timeout=35)
    r=next(l.split() for l in row.splitlines() if l.startswith("FRAME "))
    return r[1],*map(float,r[2:])
for d,j,k,target in [(2588,8000,3,27.8),(2251,46500,3,28.8),(2251,23000,2,28.8),(1687,20000,2,23.2)]:
    init=run('old',d,j,k,13,0)[1]
    t=run('old',d,j,k,13,4096)[1]
    b=max(0,min(18000,int(4096*(target-init)/max(1,t-init))))
    print('AOT86 base',d,j,k,init,t,b,flush=True)
    r=[]
    for i in range(6):
        a,z=[run(v,d,j,k,32,b) for v in (('old','new') if i%2==0 else ('new','old'))]
        if i%2:a,z=z,a
        assert a[0]==z[0],(a,z)
        r.append((a[1],z[1],a[1]-z[1],a[2]-z[2],a[3]-z[3]))
    print('AOT86 paired',d,j,k,'old new delta p95delta worstDelta',*[round(st.median(c),4) for c in zip(*r)],'pairs',[round(x[2],3) for x in r],flush=True)
