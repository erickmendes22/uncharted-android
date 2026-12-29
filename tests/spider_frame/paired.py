"""Paired runs of the same guest inputs with identical FEX policy."""
import os, statistics, subprocess
env=dict(os.environ,FEX_HOSTFEATURES="disablesve")
for d,a,b in [(1801,613,618),(1136,808,862)]:
    for tso in ['0','1']:
        results=[[],[]]
        checksum=None
        for pair in range(4):
            for mode in (pair%2,1-pair%2):
                exe=['.cpu/ref','.cpu/frame'][mode]
                out=subprocess.check_output([exe,'.cpu/guest.bin',str(d),str(a),str(b),'64'],
                        env=dict(env,BB_SPIDER_NO_TSO=tso),timeout=40,text=True)
                row=next(s.split() for s in out.splitlines() if s.startswith("RESULT "))
                if not checksum: checksum=row[4:6]
                assert checksum==row[4:6]
                results[mode].append(list(map(float,row[6:])))
        med=lambda vs:[round(statistics.median(col),3) for col in zip(*vs)]
        delta=[round(x[-3]-y[-3],3) for x,y in zip(*results)]
        print('summary',d,'no-tso',tso,'ref',med(results[0]),'new',med(results[1]),'paired',delta,flush=True)
