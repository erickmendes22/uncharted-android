"""Size on the reference alone. Across a pair only the translator changes."""
import os, statistics, subprocess
env=dict(os.environ,FEX_HOSTFEATURES="disablesve")
def run(d,a,b,scope,look,n):
    exe='.cpu/frame' if scope>=0 else '.cpu/ref'
    opts=dict(env,BB_SPIDER_FEX_SCOPE=str(max(0,scope)),BB_SPIDER_NO_TSO="0")

    if look: opts['BB_SPIDER_FEX_ADJACENT']=str(look)
    out=subprocess.check_output([exe,'.cpu/guest.bin',str(d),str(a),str(b),str(n)],env=opts,timeout=60,text=True)
    assert "TSO=1 " in out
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
# Report a fixed control, then the log-sized CPU budgets with both allocators.
def calibrated(draws, a, b, main, render):
    dims=size(draws,a,b,main,render)
    bench(*dims,[(2,15)],6,64)
# Cover small and unbalanced work, partial batches and both alternative
# memory layouts. Scope zero must preserve the fallback as well.
for layout in ('heap','shared'):
    if layout=='shared':env['PAGE_MODEL']='1'
    for dims in ((1,1,1),(11,2,37),(12,47,5),(13,11,33),(191,113,225),(417,347,128)):
        oracle=run(*dims,-1,0,5)[0]
        for mode in [(0,0),(2,15)]:
            assert oracle==run(*dims,*mode,5)[0],(dims,mode)
    print('oracle ok',layout,flush=True)
env.pop('PAGE_MODEL',None)
print('summary fixed',flush=True)
bench(1801,613,618,[(2,15)],3,36)
print('summary heap',flush=True)
calibrated(1801,613,618,26.77,27.67)
print('summary shared',flush=True)
env["PAGE_MODEL"]="1"
calibrated(1801,613,618,26.77,27.67)
calibrated(1136,808,862,22.41,26.72)
