"""Compare the same synchronization workload on .80 and the checkout.

Run from the project root. AArch64 also exercises the actual FEX ABI
adapters. No GPU, game assets, guest instructions or FPS projections.
"""
from pathlib import Path
from tempfile import TemporaryDirectory
import os
import platform
import re
import subprocess
import sys

REF = "64117197c22af837ad6f2a33d7798d8807f7c255"
ROUNDS = int(sys.argv[1]) if len(sys.argv) > 1 else 6
ARM = platform.machine() == "aarch64"


def build(root, src, name):
    binary = root / name
    args = ["gcc", "-I"+str(src), "-I.", "-O3", "-pthread", "-ffunction-sections",
            "-fdata-sections", "-Wl,--gc-sections", "-DBB_SPIDER_FEX"]
    if name == "candidate":
        args.append("-DCANDIDATE")
    if ARM:
        asm = root / (name+".s")
        code = (src / "guest_cpu_fex.cpp").read_text()
        blocks = re.findall(r'asm\(R"\((.*?)\)"\);', code, re.S)
        asm.write_text("\n".join(b for b in blocks if "bb_call_" in b))
        assert "bb_call_host:" in asm.read_text()
        args.append(str(asm))
    subprocess.run(args+["tests/test_spider_hle.c", "-o", binary], check=True)
    subprocess.run([binary], check=True, timeout=15)
    return binary


def percentiles(values):
    data = sorted(values)
    return [round(data[int(p*len(data))]/1e6, 4) for p in (.5, .95, .99)]


def compare(binaries, workers, draws, stride, handoffs):
    samples, sums = [[], []], set()
    args = list(map(str, [workers, draws, stride, handoffs]))
    for repeat in range(ROUNDS):
        for k in (repeat % 2, 1-repeat % 2):
            lines = subprocess.check_output([binaries[k], *args], timeout=45).splitlines()
            assert len(lines) == 257
            sums.add(lines[-1])
            samples[k].extend(map(int, lines[:-1]))
    assert len(sums) == 1, "output mismatch"
    old, new = map(percentiles, samples)
    print(*args, "ref", old, "candidate", new, "median delta", round(old[0]-new[0],4), flush=True)


with TemporaryDirectory() as temp:
    root = Path(temp)
    if "SPIDER_BASE_SRC" in os.environ:
        old = Path(os.environ["SPIDER_BASE_SRC"])
    else:
        archive = subprocess.check_output(["git", "archive", REF, "src"])
        subprocess.run(["tar", "xf", "-", "-C", root], input=archive, check=True)
        old = root / "src"
    binaries = build(root, old, "ref"), build(root, Path("src"), "candidate")
    print(platform.machine(), "samples per variant", 256*ROUNDS,
          "threads iterations poll_stride handoffs [p50 p95 p99] ms", flush=True)
    for draws, handoffs in [(1136, 8), (1801, 16)]:
        for w, stride, h in [(1, 16, 0), (4, 16, 0), (4, 2, 0), (4, 16, handoffs)]:
            compare(binaries, w, draws, stride, h)
