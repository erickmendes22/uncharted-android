"""Size on the reference alone. Across a pair only the translator changes."""
import os, statistics, subprocess
env=dict(os.environ,FEX_HOSTFEATURES="disablesve")
def run(d,a,b,scope,look,n):
    exe='.cpu/frame' if scope>=0 else '.cpu/ref'
    opts=dict(env,BB_SPIDER_FEX_SCOPE=str(scope%10),BB_SPIDER_NO_TSO=str(int(scope>=10)))
    if look: opts['BB_SPIDER_FEX_ADJACENT']=str(look)
    out=subprocess.check_output([exe,'.cpu/guest.bin',str(d),str(a),str(b),str(n)],env=opts,timeout=60,text=True)
    row=next(s.split() for s in out.splitlines() if s.startswith("RESULT "))
    return row[4:6], list(map(float,row[6:]))

def size(d,a,b,main,render):
    for _ in range(2):
        _,t=run(d,a,b,-1,0,19)
        print('sizing',d,a,b,t[0],t[3],t[-3],flush=True)
        a,b=max(1,round(a*main/t[0])),max(1,round(b*render/t[3]))
    return d,a,b

def bench(d,a,b,cases,repeats=3,n=36):
    cases=[(-1,0)]+cases
    results={c:[] for c in cases}
    checksum=None
    for pair in range(repeats):
        for profile in (cases if pair%2==0 else reversed(cases)):
            check,times=run(d,a,b,*profile,n)
            if not checksum: checksum=check
            assert checksum==check
            results[profile].append(times)
    for profile,series in results.items():
        med=[round(statistics.median(col),3) for col in zip(*series)]
        delta=[round(x[-3]-y[-3],3) for x,y in zip(results[(-1,0)],series)]
        print('summary',d,a,b,profile,'role',med[0],med[3],'total',med[-3:],'delta',delta,'median',statistics.median(delta),flush=True)
print('host',subprocess.getoutput("lscpu | grep -E 'Model name|L[123].*cache'"),flush=True)
cases=[(2,m) for m in (14,4110,8206,2062,3086,3598)]
bench(1801,613,618,cases[:2],3,30)
bench(*size(1801,613,618,26.77,27.67),cases,3,30)
