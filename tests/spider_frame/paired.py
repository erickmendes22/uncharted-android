"""Compare sub-block scheduling and independent adjacent-line hints."""
import os, statistics, subprocess
env=dict(os.environ,FEX_HOSTFEATURES="disablesve")
d,a,b=1801,613,618
cases=[(-1,0),(2,0),(2,1),(2,2),(2,3),(2,6),(2,7),(2,10),(2,15),(2,31),(2,63)]
results={c:[] for c in cases}
checksum=None
for pair in range(3):
    for profile in (cases if pair%2==0 else reversed(cases)):
        scope,prefetch=profile
        exe='.cpu/frame' if scope>=0 else '.cpu/ref'
        opts=dict(env,BB_SPIDER_FEX_SCOPE=str(scope))
        if prefetch: opts['BB_SPIDER_FEX_ADJACENT']=str(prefetch)
        out=subprocess.check_output([exe,'.cpu/guest.bin',str(d),str(a),str(b),'38'],env=opts,timeout=40,text=True)
        row=next(s.split() for s in out.splitlines() if s.startswith("RESULT "))
        if not checksum: checksum=row[4:6]
        assert checksum==row[4:6]
        results[profile].append(list(map(float,row[6:])))
for profile,series in results.items():
    med=[round(statistics.median(col),3) for col in zip(*series)]
    print('summary',profile,med,'all',[v[-3] for v in series],flush=True)
