"""Offline log gate. Run locally with two exported logs, or --self-test."""
import re
import sys
from pathlib import Path
from statistics import mean, median
from math import isfinite
from random import Random

def windows(s, after):
    chunks=re.split(r'(?=^Frame stats: )',s,flags=re.M)
    rows=[]
    for i,frame in enumerate(chunks[1:],1):
        block=chunks[i if after else i-1]
        if block.count('GPU profile: ')!=1: continue
        gpu=block.split('GPU profile: ')[1]
        if not re.search(r'valid (?:1[2-9]|[2-9]\d|\d{3,}), discarded 0, dropped marks 0 ',gpu): continue
        if 'frames not ready 0, intervals out of order 0' not in gpu: continue
        if '; 0 shader/pipeline compiles,' not in frame: continue
        def get(p,t):
            m=re.search(p+r'([0-9]+(?:\.[0-9]+)?)',t)
            if not m: raise ValueError(p)
            return float(m[1])
        try:
            c=frame.split('Elden draw coverage/frame: ')[1].splitlines()[0]
            work=[get(x,c) for x in ['G-buffer ','shadow ','other color ','other depth ']]
            if min(work)<=0 or work[0]<700 or get(r'\(VRS ',c)!=0:continue
            total=get('^',gpu)
            gap=get('GPU load inter-submit gap: ',gpu)
            active=total-gap
            groups=[get('GPU load '+x+': ',gpu) for x in ['G-buffer','depth only','other color','compute','transfer','other']]
            if abs(sum(groups)-active)>.06 or active<=0:continue
            metrics=[active,gap,get('stage B: ',frame),get('p99 ',frame),total,get('Frame stats: ',frame),*groups]
            if all(map(isfinite,work+metrics)):rows.append((work,metrics))
        except (IndexError,ValueError):continue
    return rows

def match(a,b,heavy,limit):
    def eligible(w):return (w[0]>=1000)==heavy
    candidates=sorted((max(abs(x-y)/x for x,y in zip(u,v)),i,j)
                      for i,(u,_) in enumerate(a) for j,(v,_) in enumerate(b)
                      if eligible(u) and eligible(v))
    left=set();right=set();pairs=[]
    for d,i,j in candidates:
        if d>limit:break
        if i in left or j in right:continue
        left.add(i);right.add(j)
        pairs.append((a[i][1],b[j][1]))
    return pairs

def gate(pairs,verbose=True):
    if len(pairs)<8:
        if verbose:print('insufficient pairs',len(pairs))
        return False
    ok=True
    # Resample pairs jointly. This is a stability check, not evidence of causality.
    rng=Random(211)
    samples=[rng.choices(range(len(pairs)),k=len(pairs)) for _ in range(1000)]
    for k,(label,target) in enumerate(zip(['active','gap','B','p99','interval','FPS','Gbuf','depth','color','compute'],[2,.7,1,0,0,None,None,None,None,None])):
        diffs=[x[k]-y[k] for x,y in pairs]
        if target is not None:
            low=sorted(sum(diffs[i] for i in ix)/len(ix) for ix in samples)[49]
            ok &= low>=target and median(diffs)>=target and mean(diffs)>=target
        if verbose:
            print(label,round(mean(x[k] for x,y in pairs),3),round(mean(y[k] for x,y in pairs),3),
                  'delta',round(mean(diffs),3),'median',round(median(diffs),3),
                  'p05',round(low,3) if target is not None else '-')
    return ok

def compare(a,b):
    def config(s):
        return tuple(re.search('^'+x+'(.*)$',s,re.M)[1] for x in ('Launcher patch arguments: ','Guest CPU: '))
    if config(a)!=config(b):return False
    passed=True
    for after in [True,False]:
        x,y=windows(a,after),windows(b,after)
        for heavy in (True,False):
            ps=match(x,y,heavy,.10)
            strict=match(x,y,heavy,.05)
            print('after',after,'heavy',heavy,'pairs',len(ps),'strict',len(strict))
            passed &= gate(ps)
            if len(strict)>=8: passed &= gate(strict,False)
    return passed

def self_test():
    a=[18,1.6,11,25,19.6,51,8,4,5,1]
    b=[15,.8,9,22,15.8,60,6,3,5,1]
    assert gate([(a,b)]*10,False)
    assert not gate([(a,b)]*7,False)
    for i in range(5):
        bad=b.copy();bad[i]=a[i]+.5
        assert not gate([(a,bad)]*10,False)
    assert not gate([(a,b)]*8+[(a,a)]*2,False)
    assert not gate([(a,a)]*10,False)
    assert not windows('PASS: Vulkan preservation traffic model met timing target',True)
    r=([1010,500,330,140],a)
    assert len(match([r,r],[r],True,.1))==1 and not match([r],[r],False,.1)
    print('PASS')
if __name__=='__main__':
    if sys.argv[1:]==['--self-test']:self_test()
    else:
        passed=compare(*(Path(p).read_text() for p in sys.argv[1:]))
        print('PASS' if passed else 'REJECT')
        sys.exit(0 if passed else 1)
