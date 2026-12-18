#!/usr/bin/env bash
set -euo pipefail
: "${WORK:?}" "${NDK:?}"
src="$WORK/orbis-pkg"
if [ ! -d "$src/.git" ]; then git init -q "$src"; git -C "$src" remote add origin https://github.com/videobitva/orbis.git; fi
git -C "$src" fetch -q --depth 1 origin 13f1294a87a53d54f82feec56acbfd03f50667a9
git -C "$src" checkout -q --detach FETCH_HEAD
git -C "$src" restore --source=HEAD -- orbis-pkg-util/src/extract/mod.rs
# Keep extracted entries below the selected destination.
python3 - "$src/orbis-pkg-util/src/extract/mod.rs" <<'PYTHON'
from pathlib import Path
import sys
p=Path(sys.argv[1])
s=p.read_text()
mark='let item_output = output.join(name_str);'
assert s.count(mark)==1
s=s.replace(mark, r"""if name_str.is_empty() || name_str == "." || name_str == ".." ||
            name_str.contains('/') || name_str.contains('\\') {
            return Err(ExtractError::UnsupportedFileName { path: name_str.to_string() });
        }
        """+mark)
p.write_text(s)
PYTHON
rustup target add aarch64-linux-android
export CARGO_TARGET_AARCH64_LINUX_ANDROID_LINKER="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android33-clang"
export CC_aarch64_linux_android="$CARGO_TARGET_AARCH64_LINUX_ANDROID_LINKER"
export AR_aarch64_linux_android="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-ar"
cargo build --manifest-path "$src/Cargo.toml" --locked --release --target aarch64-linux-android --target-dir "$WORK/orbis-cargo" -p orbis-pkg-util
mkdir -p "$WORK/pkg"
cp "$WORK/orbis-cargo/aarch64-linux-android/release/orbis-pkg-util" "$WORK/pkg/liborbis_pkg.so"
