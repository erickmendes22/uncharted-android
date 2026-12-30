"""Negative controls. Times are device window means, not per-frame percentiles."""
import math
import statistics

def accepted(pairs,goal):
    if not pairs:
        return False
    gains=[a-b for a,b in pairs]
    return min(gains)>=0 and statistics.median(gains)>=goal

def same_profile(reference,subject):
    # A placement-only difference must never be credited as a code change.
    return reference==subject


def aligned_baseline(target, measured):
    """Frame, ordered worker wait, Main, Render, GPU command and DrawRec CPU ms."""
    limits = (.10, .15, .20, .20, .20, .20)
    return (len(target) == len(measured) == len(limits)
            and all(x > 0 and abs(y / x - 1) <= limit
                    for x, y, limit in zip(target, measured, limits)))

def qualifies(aa, gain, p95_gain, worst_gain, goal=3):
    """Per workload and placement. A median across workloads cannot hide a miss."""
    values = (aa, gain, p95_gain, worst_gain, goal)
    return (all(math.isfinite(x) for x in values) and abs(aa) < .5
            and gain >= goal and min(p95_gain, worst_gain) >= 0)

def check():
    # .86 222117 and .87 230746, mode 0. One-to-one, draws >=1500,
    # within 5% draws and 8% direct dispatches. Retain the faster .87 window.
    measured=[(20.2,23.2),(20.3,23.2),(25.3,28.0),(31.3,26.0),(21.8,29.3)]
    assert round(statistics.median(b-a for a,b in measured),2)==2.90
    assert not accepted(measured,0)
    assert not same_profile(("shared",12),("free",12))
    assert not same_profile(("free",2),("free",12))
    assert same_profile(("free",2),("free",2))
    assert not accepted([(25,21),(25,21),(25,26)],3)
    assert not accepted([(25,25)],3)
    assert accepted([(25,22),(26,22)],3)
    heavy = (26.3, 7.31, 9.34, 16.19, 12.52, 12.90)
    assert aligned_baseline(heavy, (26.36, 7.14, 9.35, 16.19, 12.59, 12.97))
    assert not aligned_baseline(heavy, (26.3, 9.21, *heavy[2:]))
    assert not aligned_baseline(heavy, (29.71, 7.28, 8.96, 20.27, 12.37, 12.92))
    assert not aligned_baseline(heavy, heavy[:-1])
    assert not qualifies(.95, 3.88, 3.01, 1.43)
    assert not qualifies(.03, 3.63, 1.95, -5.85)
    assert not qualifies(.01, 2.93, 3.15, 2.10)
    assert not qualifies(.04, float("nan"), 1, 1)
    assert qualifies(.08, 3, 0, 0)
    print("Recorded .87 regression rejected. One good topology cannot override a failing one.")

if __name__=='__main__':
    check()
