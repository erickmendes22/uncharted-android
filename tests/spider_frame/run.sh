#!/usr/bin/env bash
set -euo pipefail
D=tests/spider_frame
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
FEX_DUMPIR="$PWD/.cpu/ir" FEX_PASSMANAGERDUMPIR=beforeopt BB_SPIDER_FEX_SCOPE=2 BB_SPIDER_FEX_ADJACENT=7 DUMP_GUEST=1 FEX_HOSTFEATURES=disablesve .cpu/frame .cpu/guest.bin 1801 613 618 8
find .cpu/ir -type f -name '*-pre.ir' -printf '%s %p\n' | sort -rn | head -1 | cut -d' ' -f2- | xargs -r cat
if cmp -s .cpu/ref .cpu/frame; then echo "unchanged binary"; exit 1; fi
python3 "$D/paired.py"
if test -s .cpu/jit.bin; then objdump -D -b binary -maarch64 .cpu/jit.bin; fi
