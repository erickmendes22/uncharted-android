#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Generic Bionic compiler from TLOU, ABI 2 runtime from Driveclub. No guest data.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$WORK/elden-bbr/src"
cd "$WORK/elden-bbr"
base="https://raw.githubusercontent.com/erickmendes22/driveclub-recomp-Arm64-Aot-/1d1ab4c541e59cfedd56e2ebd6ac465c98c41329"
for f in guest_state.h guest_cpu_atomics.h guest_cpu_native.h guest_cpu_aot_slots.h guest_cpu.h guest_cpu_aot.cpp guest_cpu_native.cpp host_call_arm64.S guest_cpu_cpuid.h guest_cpu_aot_hooks.inc; do
  path=cpu/aot
  case "$f" in guest_cpu.h|guest_cpu_aot_slots.h) path=src;; esac
  curl -fsSL --retry 3 "$base/$path/$f" -o "src/$f"
done
python3 "$here/adapt_bbr.py" "$PWD/src"
stage="$PWD/out/android-aot"
archive="$stage/download/tlou-0.2.1-aot-tools.apk"
digest=7a06c68cc005c3855f176458dce88d216ab63dd47f5f0be147e7452578fe15e6
url=https://github.com/erickmendes22/tlou-remastered-android/releases/download/0.2.1-android-bionic/TheLastOfUsRemastered-Android-v0.2.1-AOTNative.apk
if [[ ! -f "$archive" && $# == 0 ]]; then
    mkdir -p "$(dirname "$archive")"
    curl --fail --location --silent --show-error --retry 3 "$url" -o "$archive.part"
    echo "$digest  $archive.part" | sha256sum -c -
    mv "$archive.part" "$archive"
fi
echo "$digest  $archive" | sha256sum -c -
python3 - "$archive" "$stage" <<'PY'
from hashlib import sha256
from io import BytesIO
from pathlib import Path
import struct
import sys
from zipfile import ZipFile

with ZipFile(sys.argv[1]) as donor, ZipFile(BytesIO(donor.read("assets/tools.zip"))) as tools:
    compiler = tools.read("bin/libbbrecomp.so")
    if (compiler[:6] != b"\x7fELF\x02\x01" or struct.unpack_from("<H", compiler, 18)[0] != 183 or
            b"3-tlou-string" not in compiler):
        raise SystemExit("GoW III's pinned AArch64 compiler was not present")
    stage = Path(sys.argv[2])
    binary = stage / "jniLibs/arm64-v8a/libbbrecomp.so"
    binary.parent.mkdir(parents=True, exist_ok=True)
    binary.write_bytes(compiler)
    binary.chmod(0o755)
    assets = stage / "assets/aot"
    bundle = ("helpers-aarch64.o", "libbbcpu-stub.so", "libm.so", "libclang_rt.builtins-aarch64-android.a")
    files = [f"aot/bundle/{name}" for name in bundle]
    files += [name for name in tools.namelist() if name.startswith("aot/licenses/") and
              not name.endswith("/") and Path(name).parent == Path("aot/licenses")]
    for name in files:
        target = assets.parent / name
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(tools.read(name))
    (assets / "VERSION").write_text("bb-recomp 1.3.0 / 3-tlou-string\n")
    (assets / "upstream.sha256").write_text(sha256(compiler).hexdigest() + "\n")
    print("Staged GoW III local compiler (ARM64, 3-tlou-string) and its link inputs.")
PY

echo "a42fcf9c813a3da652b607c9b49a425e227ac40171842018b19d663c7406c78d  $stage/jniLibs/arm64-v8a/libbbrecomp.so" | sha256sum -c -
