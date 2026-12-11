#!/usr/bin/env bash
# Pinned Khronos optimizer/validator, used only on Elden's failed startup compute.
set -euo pipefail
: "${NDK:?Android NDK required}" "${DEPS:?dependency directory required}"
revision=a62abcb402009b9ca5975e6167c09f237f630e0e
headers=aa6cef192b8e693916eb713e7a9ccadf06062ceb
src="$DEPS/src/spirv-tools"
build="$DEPS/build/spirv-tools"
prefix="$DEPS/prefix"
stamp="$DEPS/build/spirv-tools-$revision.done"
if [ -f "$stamp" ] && [ -f "$prefix/lib/libSPIRV-Tools-opt.a" ] &&
   [ -f "$prefix/lib/libSPIRV-Tools.a" ] && [ -f "$prefix/include/spirv-tools/optimizer.hpp" ]; then
    exit 0
fi
fetch_rev() {
    local dir="$1" url="$2" sha="$3"
    if [ -d "$dir/.git" ] && [ "$(git -C "$dir" rev-parse HEAD)" = "$sha" ]; then return; fi
    rm -rf "$dir"
    mkdir -p "$dir"
    git -C "$dir" init -q
    git -C "$dir" fetch -q --depth 1 "$url" "$sha"
    git -C "$dir" checkout -q --detach FETCH_HEAD
}
mkdir -p "$DEPS/src" "$DEPS/build" "$prefix/lib" "$prefix/include"
fetch_rev "$src" https://github.com/KhronosGroup/SPIRV-Tools.git "$revision"
fetch_rev "$src/external/spirv-headers" https://github.com/KhronosGroup/SPIRV-Headers.git "$headers"
cmake -S "$src" -B "$build" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM="${API:-33}" -DANDROID_STL=c++_shared \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS_RELEASE="-O1 -DNDEBUG" \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON -DSPIRV_SKIP_TESTS=ON \
    -DSPIRV_SKIP_EXECUTABLES=ON -DSKIP_SPIRV_TOOLS_INSTALL=ON \
    -DSPIRV_WERROR=OFF -DSPIRV_TOOLS_BUILD_STATIC=ON -DBUILD_SHARED_LIBS=OFF
cmake --build "$build" --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-2}" --target SPIRV-Tools-opt SPIRV-Tools-static
cp "$build/source/opt/libSPIRV-Tools-opt.a" "$build/source/libSPIRV-Tools.a" "$prefix/lib/"
cp -r "$src/include/spirv-tools" "$prefix/include/"
touch "$stamp"
