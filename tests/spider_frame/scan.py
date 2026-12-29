"""Probe non-default options, preserving the calibrated work for every run."""
import os, subprocess
cases = [
    {}, {"BB_SPIDER_NO_TSO":"1"}, {"FEX_MULTIBLOCK":"0"},
    {"FEX_MAXINST":"128"}, {"FEX_MAXINST":"64"},
    {"FEX_HOSTFEATURES":"disablesve,disablelrcpc2"},
    {"FEX_HOSTFEATURES":"disablesve,disablelrcpc,disablelrcpc2"},
    {"FEX_MULTIBLOCK":"0","BB_SPIDER_NO_TSO":"1"},
    {"FEX_MAXINST":"128","BB_SPIDER_NO_TSO":"1"},
    {"FEX_MAXINST":"64","BB_SPIDER_NO_TSO":"1"},
    {"TEST_HUGE":"1"},{"TEST_HUGE":"1","BB_SPIDER_NO_TSO":"1"},
]
def run(case):
    env=dict(os.environ,FEX_HOSTFEATURES='disablesve')
    env.update(case)
    cmd=['.cpu/frame','.cpu/guest.bin','1801','613','618','48']
    out=subprocess.check_output(cmd,env=env,timeout=30,text=True)
    fields=next(l.split() for l in out.splitlines() if l.startswith("RESULT "))
    print("trial",case,fields[6],fields[9],fields[-3:],flush=True)
    return fields[4:6]
ref=run({'DUMP_GUEST':'1'})
for group in [cases,list(reversed(cases))]:
    for case in group:
        assert ref==run(case)
