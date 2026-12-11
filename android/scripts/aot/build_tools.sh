#!/usr/bin/env bash
# Build the offline tools. LLVM/Clang 22 development files must already be installed.
# WORK is outside the source repository; neither tools nor guest code enter an APK.
set -euo pipefail
HERE=$(cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(cd -- "$HERE/../../.." && pwd)
WORK=${WORK:?WORK=<private directory for offline AOT tools>}
LLVM_CONFIG=${LLVM_CONFIG:-llvm-config-22}
JOBS=${CMAKE_BUILD_PARALLEL_LEVEL:-2}
REMILL_REV=56918a8c2554088e93389e97d292f4035286506c
LLVM_PREFIX=$($LLVM_CONFIG --prefix)
LLVM_BIN=$($LLVM_CONFIG --bindir)
case "$($LLVM_CONFIG --version)" in 22.*) ;; *) echo 'LLVM 22 is required for the pinned lifter' >&2; exit 2;; esac
export CC=$LLVM_BIN/clang CXX=$LLVM_BIN/clang++
export CMAKE_BUILD_PARALLEL_LEVEL=$JOBS
mkdir -p "$WORK"
R=$WORK/remill
if [ ! -d "$R" ]; then
    git init -q "$R"
    git -C "$R" remote add origin https://github.com/lifting-bits/remill.git
    git -C "$R" fetch -q --depth 1 origin "$REMILL_REV"
    git -C "$R" -c advice.detachedHead=false checkout -q FETCH_HEAD
fi
[ "$(git -C "$R" rev-parse HEAD)" = "$REMILL_REV" ] || { echo 'Remill source revision differs' >&2; exit 2; }
for patch in "$ROOT"/android/scripts/remill/patches/*.patch; do
    if ! git -C "$R" apply --reverse --check "$patch" 2>/dev/null; then
        git -C "$R" apply --check "$patch"
        git -C "$R" apply "$patch"
    fi
done
cp "$ROOT/android/scripts/remill/PS4_AVX.cpp" "$R/lib/Arch/X86/Semantics/PS4_AVX.cpp"
python3 - "$R/lib/Arch/X86/Runtime/Instructions.cpp" <<'PY'
import pathlib,sys
p=pathlib.Path(sys.argv[1]); source=p.read_text()
include='#include "lib/Arch/X86/Semantics/PS4_AVX.cpp"'
if include not in source:
 source=source.replace('#include "lib/Arch/X86/Semantics/XSAVE.cpp"', '#include "lib/Arch/X86/Semantics/XSAVE.cpp"\n'+include)
 p.write_text(source)
PY
cmake -G Ninja -S "$R/dependencies" -B "$R/dependencies/build" \
    -DUSE_EXTERNAL_LLVM=ON -DENABLE_SLEIGH=ON -DCMAKE_PREFIX_PATH="$LLVM_PREFIX"
cmake --build "$R/dependencies/build" -j"$JOBS"
cmake -G Ninja -S "$R" -B "$R/build" -DREMILL_FETCH_SLEIGH=OFF \
    -DREMILL_ENABLE_TESTING=OFF -DREMILL_BUILD_SPARC32_RUNTIME=OFF \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$R/dependencies/install;$LLVM_PREFIX" \
    -DCMAKE_INSTALL_PREFIX="$R/install"
cmake --build "$R/build" -j"$JOBS"
cmake --install "$R/build"
cmake -G Ninja -S "$ROOT/android/tools/ps4lift" -B "$WORK/ps4lift-build" \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$R/install;$R/dependencies/install;$LLVM_PREFIX"
cmake --build "$WORK/ps4lift-build" -j"$JOBS"
"$WORK/ps4lift-build/ps4lift" --version
"$WORK/ps4lift-build/ps4aot-bundle" --version
