"""Paired, wall-clock measurements. Only the reference sizes the synthetic jobs.
The CPU budgets for size selection are from earlier Spider-Man captures. The
workload is a model, not a replay of guest instructions or an Android FPS test.
"""
import os
import statistics
import subprocess

def run(d, a, b, frames, profile):
    env = dict(os.environ, BB_SPIDER_NO_TSO=str(profile & 1),
               BB_SPIDER_FIXED_L1=str(profile >> 1), FEX_HOSTFEATURES='disablesve')
    command = ['.cpu/frame', '.cpu/guest.bin', *map(str,(d,a,b,frames))]
    proc = subprocess.run(command, capture_output=True, text=True, env=env, timeout=60)
    if proc.returncode:
        print(proc.stdout,proc.stderr,flush=True)
        proc.check_returncode()
    line = next(s for s in proc.stdout.splitlines() if s.startswith('RESULT '))
    policy = next(s for s in proc.stdout.splitlines() if 'FEX config:' in s)
    assert ('TSO=%d ' % (1-(profile&1))) in policy and ('dynamicL1=%d' % (1-(profile>>1))) in policy, policy
    parts = line.split()
    return parts[4:6], [float(x) for x in parts[6:]]

for draws, target in ((1801,(26.77,27.67)), (1136,(22.41,26.72))):
    visits=[160,160]
    for _ in range(2):
        _, timing=run(draws,*visits,19,0)
        print('sizing',draws,visits,timing,flush=True)
        visits=[max(1,round(v*goal/t)) for v,goal,t in zip(visits,target,timing[::3])]
    samples={k:[] for k in range(4)}
    checksum=None
    for repeat in range(4):
        for profile in ((0,1,3,2),(2,3,1,0),(3,0,2,1),(1,2,0,3))[repeat]:
            sums,timing=run(draws,*visits,64,profile)
            if checksum is None: checksum=sums
            assert checksum==sums, (profile,checksum,sums)
            print('sample',draws,*visits,profile,*timing,flush=True)
            samples[profile].append(timing)
    for profile,measurements in samples.items():
        med=[round(statistics.median(col),4) for col in zip(*measurements)]
        delta=[round(ref[-3]-t[-3],4) for ref,t in zip(samples[0],measurements)]
        print('summary',draws,*visits,profile,med,'paired',delta,'delta',statistics.median(delta),flush=True)
