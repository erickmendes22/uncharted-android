#!/usr/bin/env bash
set -euo pipefail
D=tests/spider_frame
# Compare real DrawPipe headers at identical packet counts. Test-only host adapters.
tmp=$(mktemp -d)
mkdir -p "$tmp/common" "$tmp/base" "$tmp/bin"
printf '#include <cassert>\n#define ASSERT(x) assert(x)\n' > "$tmp/common/assert.h"
echo 'namespace Common { inline void SetCurrentThreadName(const char*) {} }' > "$tmp/common/thread.h"
base=a4c7348b6c500e246a5dd793a2b1b424da45018b
git fetch -q --depth 1 origin "$base"
# Preserve initial layout and Main polling budget. Exercise the Render-only guard below.
for f in gpu/shim/bbport_android_cpu.h src/spider_aot/spider_cpu_wait.h; do
    git show "$base:$f" | cmp - "$f"
done
# Allow the guarded Render trial but keep the other placement paths byte-identical.
adpf=gpu/shim/bbport_adpf.cpp
git show "$base:$adpf" > "$tmp/reference-adpf.cpp"
other_affinities() {
    sed -n '/^void PrepareSpiderManAffinity(/,/^bool SetDrawMask(/p; /^bool RestoreDrawPlacement(/,/^bool Sample(/p' "$1"
}
other_affinities "$tmp/reference-adpf.cpp" > "$tmp/affinities"
test -s "$tmp/affinities"
cmp "$tmp/affinities" <(other_affinities "$adpf")
# The frame-end hook lives outside the Main retry code.
work=src/spider_aot/guest_cpu_spider_work_wait.inc
git show "$base:$work" > "$tmp/reference-work.inc"
main_retry() { sed -n '/^struct WorkRetry {/,/^void InstallWorkWaits() {/p' "$1"; }
cmp <(main_retry "$tmp/reference-work.inc") <(main_retry "$work")
pipe=gpu/shadps4/video_core/renderer_vulkan
git show "$base:$pipe/vk_draw_pipe.h" > "$tmp/base/vk_draw_pipe.h"
flags=(-std=c++20 -O2 -pthread -UNDEBUG -I"$tmp" -Igpu/shim -Igpu/shadps4)
g++ "${flags[@]}" "$D/relief89.cpp" -o "$tmp/bin/relief89"
"$tmp/bin/relief89"
g++ "${flags[@]}" "$D/draw90.cpp" -o "$tmp/bin/draw90"
timeout 40 "$tmp/bin/draw90"
BB_SPIDER_CUMULATIVE=1 timeout 40 "$tmp/bin/draw90"
# Use production AOT dispatcher and ABI in both arms. Select Android paths
# for the Linux ARM64 runner without defining Android macros in system headers.
git archive "$base" src/spider_aot src/runtime.h src/runtime_mutex.c | tar -x -C "$tmp/base"
for tag in old new; do
    root=.
    opts=(-I"$pipe" -DCANDIDATE)
    if [ "$tag" = old ]; then root="$tmp/base"; opts=(-I"$tmp/base" -DCANDIDATE); fi
    src="$root/src/spider_aot"
    mkdir -p "$tmp/$tag-src"
    sed 's/defined(__ANDROID__) \&\& defined(__aarch64__)/defined(__aarch64__)/g' "$src/guest_cpu_aot.cpp" > "$tmp/$tag-src/guest_cpu_aot.cpp"
    sed 's/defined(__ANDROID__) \&\& defined(__aarch64__)/defined(__aarch64__)/g' "$root/src/runtime_mutex.c" > "$tmp/$tag-src/rt.c"
    clang-18 -O2 -DBB_SPIDER_AOT -I"$src" -I"$root/src" -ffunction-sections -c "$tmp/$tag-src/rt.c" -o "$tmp/$tag.o"
    clang++-18 "${flags[@]}" "${opts[@]}" -I"$tmp/$tag-src" -I"$src" -I"$root/src" -DBB_SPIDER_AOT \
        -ffunction-sections -fdata-sections -Wl,--gc-sections "$D/frame87.cpp" "$src/host_call_arm64.S" \
        "$src/guest_cpu_native.cpp" "$tmp/$tag.o" -ldl -o "$tmp/bin/$tag"
done
sed -n '/^bool PauseIfKnown(GuestState\* s, uint64_t vaddr);/,/^void Install() {/p' src/spider_aot/guest_cpu_spider_wait.inc | sed '$d' > "$tmp/routing.inc"
clang++-18 "${flags[@]}" "$D/route86.cpp" -o "$tmp/route"
"$tmp/route"
clang++-18 "${flags[@]}" "$D/scene86.cpp" -o "$tmp/scene"
timeout 45 "$tmp/scene"
clang++-18 "${flags[@]}" "$D/ordered88.cpp" -o "$tmp/ordered88"
timeout 45 "$tmp/ordered88"
for test in spider_flow spider_render_retry android_mobile_policy; do
    clang++-18 "${flags[@]}" tests/test_"$test".cpp -o "$tmp/test"
    timeout 45 "$tmp/test"
done
clang++-18 "${flags[@]}" -I"$tmp/base" "$D/replay86.cpp" -o "$tmp/ref"
clang++-18 "${flags[@]}" -I"$pipe" -DCANDIDATE "$D/replay86.cpp" -o "$tmp/next"
python3 -u - "$tmp" <<'PY'
import statistics as st,subprocess,sys
def run(name,d,m,p):
    data=subprocess.check_output([sys.argv[1]+'/'+name,str(d),str(m),str(p)],timeout=20,text=True).split()
    return data[0],int(data[1]),*map(float,data[2:])
for d in (1687,2251,2588):
    for m,p in ((0,1),(1,3),(2,3),(2,1)):
        pairs=[]
        for n in range(10):
            a,b=[run(name,d,m,p) for name in (('ref','next') if n%2==0 else ('next','ref'))]
            if n%2:a,b=b,a
            assert a[0]==b[0] and a[1]==b[1]==288
            pairs.append([a[2],b[2],a[2]-b[2],a[3]-b[3],a[4]-b[4]])
        print('HOST86',d,m,p,'copies',a[1],b[1],'ref next gain p95gain p99gain ms',*[round(st.median(col),5) for col in zip(*pairs)])
PY

SRC=.cpu/fex
OUT=.cpu/out
# Run on Linux ARM64 using this project's unmodified JIT entry point.
clang-18 -target x86_64-linux-gnu -O2 -march=btver2 -fPIC -ffreestanding -fno-stack-protector -ffp-contract=off -c "$D/guest.c" -o .cpu/guest.o
x86_64-linux-gnu-ld -T "$D/guest.ld" --oformat=binary .cpu/guest.o -o .cpu/guest.bin
clang-18 -O2 -ffp-contract=off -c "$D/guest.c" -o .cpu/oracle.o
cat src/guest_cpu_fex.cpp "$D/probe.inc" > .cpu/inspect.cpp
link_frame() {
clang++-18 -std=c++20 -O2 -pthread -DBB_SPIDER_FEX -DARCHITECTURE_arm64=1 \
    -DFEXCORE_HAS_PRESERVE_ALL_ATTR=1 '-DFEXCORE_PRESERVE_ALL_ATTR=__attribute__((preserve_all))' \
    -DFEX_HAS_PRESERVE_ALL_ATTR=1 '-DFEX_PRESERVE_ALL_ATTR=__attribute__((preserve_all))' \
    -DFEX_DISABLE_TELEMETRY=1 -Isrc -I. -I"$SRC" -I"$OUT" -I"$SRC"/Source \
    -I"$OUT"/Source -I"$OUT"/generated -I"$SRC"/Source/Tools/CommonTools -I"$OUT"/FEXCore/Source \
    -I"$SRC"/FEXCore/include -I"$OUT"/include -I"$SRC"/External/unordered_dense/include \
    -I"$SRC"/External/fmt/include -I"$SRC"/External/xxhash -I"$SRC"/FEXHeaderUtils -I"$SRC"/CodeEmitter \
    -I"$SRC"/External/range-v3/include -I"$SRC"/External/tiny-json \
    .cpu/inspect.cpp "$D/host.cpp"  .cpu/oracle.o "$@" -Wl,--start-group \
    $(find "$OUT" -name '*.a') -Wl,--end-group -latomic -ldl -o .cpu/frame
}
link_frame
mv .cpu/frame .cpu/ref
python3 "$D/rebuild.py"
link_frame .cpu/override*.o
mkdir -p .cpu/ir
BB_SPIDER_FEX_SCOPE=2 BB_SPIDER_FEX_ADJACENT=15 DUMP_GUEST=1 FEX_HOSTFEATURES=disablesve .cpu/frame .cpu/guest.bin 1801 613 618 8
if cmp -s .cpu/ref .cpu/frame; then echo "unchanged binary"; exit 1; fi
python3 "$D/paired.py"
if test -s .cpu/jit.bin; then objdump -D -b binary -maarch64 .cpu/jit.bin; fi

if [ "$(nproc)" -ge 4 ]; then
    python3 -u "$D/paired87.py" "$tmp/bin/"
else
    echo "BLOCKED: placement replay requires at least four CPUs." >&2
    exit 1
fi
