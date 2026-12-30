"""Paired end-to-end CPU replay. No extrapolation from a placement change."""
import subprocess,statistics as st,sys,math,os
from pathlib import Path
from regression88 import check,accepted,same_profile
check()
exe=Path(sys.argv[1])
quick='--screen' in sys.argv
def run(name,d,n,serial,policy,mode,counts,jobs):
    out=subprocess.check_output([str(exe/name),*map(str,[d,jobs,n,serial,policy,mode,*counts])],timeout=35,text=True)
    profile=next(line for line in out.splitlines() if line.startswith('PROFILE '))
    queue=next(line.split() for line in out.splitlines() if line.startswith('QUEUE '))
    if int(queue[1].split('=')[1])!=(n+5)*int(os.environ.get('FRAME_GAPS',2)):
        raise RuntimeError(queue)
    row=next(line.split() for line in out.splitlines() if line.startswith('RESULT '))
    if len(row)!=10 or not all(math.isfinite(float(x)) for x in row[2:]): raise ValueError(row)
    return row[1],*map(float,row[2:]),float(queue[2].split("=")[1]),profile
def negative_control(d,counts,jobs):
    # Same executable, workload, placement, copy mode and queue publication count.
    # A difference as large as the goal invalidates this run.
    ok=True
    for place in (0,1,2,3,4,5):
        deltas=[]
        for i in range(2 if quick else 4):
            a,b=[run('old',d,20 if quick else 64,25,place,0,counts,jobs) for _ in range(2)]
            if a[0]!=b[0] or not same_profile(a[10],b[10]):raise RuntimeError('non-deterministic baseline')
            deltas.append(abs(a[1]-b[1]))
        print('A/A',d,place,'absolute differences',deltas,flush=True)
        if st.median(deltas)>=3:ok=False
    return ok
def cases(d,target):
    counts=[6000000,4500,3050,4250]
    jobs=5000 if d>=2000 else 3500
    for _ in range(2):
        cpu=run('old',d,16,25,2,0,counts,jobs)[2:6]
        counts=[max(1,round(k*t/v)) for k,t,v in zip(counts,target,cpu)]
    cpu=run('old',d,16,25,2,0,counts,jobs)[2:6]
    print('calibration',d,counts,target,flush=True)
    passed=negative_control(d,counts,jobs) if d>=2000 else True
    topology=[]
    if any(abs(v-t)>0.2*t for v,t in zip(cpu,target)):
        print('INVALID calibration',d,cpu,target)
        passed=False
    for policy in (0,2,3,4,5,1):
      for mode in ([0 if policy%2==0 else 2] if quick else [0,2,1]):
        pairs=[]
        for i in range(2 if quick else 10):
            args=[('old',0),('new',mode)]
            if i%2:args.reverse()
            serial=25 if i%4<2 else 50
            a,b=[run(v,d,20 if quick else 64,serial,policy,m,counts,jobs) for v,m in args]
            if i%2:a,b=b,a
            if a[0]!=b[0] or not same_profile(a[10],b[10]):raise RuntimeError((d,policy,mode,i))
            pairs.append([a[1],b[1],a[1]-b[1],a[7]-b[7],a[8]-b[8],a[6]-b[6],a[3],b[3],a[9],b[9]])
        med=[st.median(t) for t in zip(*pairs)]
        # Smallest gains count. Never pool a failing topology into a faster one.
        lower=sorted(x[2] for x in pairs)[1 if len(pairs)>=10 else 0]
        goal=3 if d>=2000 else 0
        topology.append((0,-med[2]))
        ok=lower>=goal and min(med[3:5])>=0 and med[5]>=-0.5
        passed &= ok
        print('pair',d,policy,mode,'ref next gain p95 worst render_elapsed_minus_cpu_delta render_cpu_ref next queue_ref next',
              *[round(x,3) for x in med],'lower',round(lower,3),'PASS' if ok else 'FAIL',flush=True)
    return passed and accepted(topology,goal)
tests=[(2033,[8.25,10.37,7.82,8.56]),(2525,[9.34,16.19,12.52,12.90]),(1604,[6.33,11.17,6.14,8.22])]
if os.getenv('FRAME_PRODUCER_SHARED') is not None or int(os.getenv('FRAME_GAPS',2))!=2:
    quick=True
    print('Non-default producer or publication count: stress control only.')
results=[cases(*case) for case in tests]
if quick or not all(results):sys.exit('BLOCKED: screening only or timing regression / goal missed')
print('CPU replay passed. Device performance remains unverified.')
