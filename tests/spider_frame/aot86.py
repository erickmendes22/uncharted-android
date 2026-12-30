"""Paired full-frame CPU simulation. Jobs are load scenarios, not a measured
mutex count. A queue publication does not necessarily follow every real park.
Keep continuous-work controls and half-budget cases to expose this dependency.
Fit the gap count and unrelated work on the old build only.

0.2.86 release measurements, ARM64 Linux, Actions run 52642135630.
Median paired frame savings vs d1fc2174, six pairs per runner (ms)
  draws  jobs     park budget   replica 1  replica 2
   2251  46500    4.54          5.0393     5.2317
   2251  46500    2.27          3.2730     3.1530
   2251  46500    0             1.1268     1.1228
   2588   8000    2.61          2.4701     2.4535
   2588   8000    0             0.1891     0.1959
All rows here use the PLT path. Only the high-wait case cleared 4 ms.
Queue gaps assume a producer can publish before the polling timeout.
The actual fraction is unknown. No GPU or game assets are used.
"""
import os,statistics as st,subprocess,sys
def run(v,d,j,k,n,b,g,plt):
    env=os.environ.copy()
    env.pop("FRAME_PLT",None)
    if plt:env["FRAME_PLT"]="1"
    env["FRAME_GAPS"]=str(g)
    row=subprocess.check_output([sys.argv[1]+'/'+v,str(d),str(j),str(k),str(n),str(b)],env=env,text=True,timeout=35)
    r=next(l.split() for l in row.splitlines() if l.startswith("FRAME "))
    return r[1],*map(float,r[2:])
def compare(d,j,k,target,park,plt=True,pairs=6):
    g=0
    if park:
        cost=st.median(run("old",d,j,k,14,4096,20,plt)[4] for _ in range(3))/20
        g=min(45,round(park/max(.05,cost)))
    def old(b):return run("old",d,j,k,16,b,g,plt)
    init=old(0)[1]
    t=old(4096)[1]
    b=max(0,min(18000,int(4096*(target-init)/max(1,t-init))))
    pilot=old(b)
    print("AOT86 base",d,j,k,"plt",plt,"budget",park,"gaps",g,"other",b,"time/park",pilot[1],pilot[4],flush=True)
    r=[]
    for i in range(pairs):
        a,z=[run(v,d,j,k,32,b,g,plt) for v in (('old','new') if i%2==0 else ('new','old'))]
        if i%2:a,z=z,a
        assert a[0]==z[0],(a,z)
        r.append((a[1],z[1],a[1]-z[1],a[2]-z[2],a[3]-z[3],a[4],z[4]))
    print('AOT86 paired',d,j,k,g,'old new delta p95delta worstDelta oldPark newPark',*[round(st.median(c),4) for c in zip(*r)],'pairs',[round(x[2],3) for x in r],flush=True)
if __name__=="__main__":
    for d,j,k,target in [(2588,8000,3,27.8),(2251,46500,3,28.8),(2251,23000,2,28.8),(1687,20000,2,23.2)]:
        compare(d,j,k,target,0,False)
    for d,j,t,p in [(2251,46500,28.8,4.54),(2588,8000,27.8,2.61)]:
        for budget in [0,p/2,p]:compare(d,j,3,t,budget)
