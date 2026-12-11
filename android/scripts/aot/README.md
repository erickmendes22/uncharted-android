# Strict native guest backend

`BB_GUEST_BACKEND=AOT` selects the native guest runtime. The Android build does
not include `guest_cpu_fex.cpp`, FEXCore, FEX Common/CommonTools or a fallback JIT.
`BB_NATIVE_SRT=ON` uses portable renderer resource-table programs and is the
Android default; it also works with the FEX guest backend. AOT requires it.

The normal public build contains the loader/runtime and renderer. Guest modules,
instruction bytes, root tables and their manifests are produced separately from
the user's prepared image. They are not copied into a public APK or source tree.

## Offline tools

Install LLVM/Clang 22 development packages, CMake, Ninja, Git and Python. Then:

```bash
WORK=/private/aot-tools LLVM_CONFIG=llvm-config-22 \
  bash android/scripts/aot/build_tools.sh
```

The script pins Remill and applies this repository's semantics patches before
building `ps4lift` and `ps4aot-bundle`. LLVM and Remill are offline tools; they are
not libraries in the Android guest runtime. The runtime ABI is defined in
`src/guest_cpu_aot.h`.

## Prepare, lift and pack

The native preparer writes `boot-linked.bin` and `boot-aot.json`. The identity is
the SHA256 of the **complete** prepared BBPROBE5 file, including link tables and
the executable-byte preparation. Every module records that same identity, its
exact guest base and its exact extent. Original data sections remain in the
prepared image and are relocated by the loader.

Supply a private directory containing `eboot.ranges`, `libc.prx.ranges`,
`libSceFios2.prx.ranges`, and the optional `libSceNpCppWebApi.prx.ranges`. Each line
contains a module-relative function address and size in hexadecimal. The existing
inventory extractor can obtain the initial function extents from `.eh_frame`;
it does not prove that all dynamically reachable code has been found.

```bash
python3 android/scripts/aot/build_modules.py \
  --boot /private/prepared/boot-linked.bin \
  --plan /private/prepared/boot-aot.json \
  --ranges-dir /private/functions \
  --work /private/aot-build \
  --output /private/prepared/aot \
  --ps4lift /private/aot-tools/ps4lift-build/ps4lift \
  --bundle /private/aot-tools/ps4lift-build/ps4aot-bundle \
  --llvm-bin /usr/lib/llvm-22/bin --ndk /opt/android-ndk-r30 \
  --no-tso
```

The packer re-derives the plan from the boot file and rejects a differing sidecar.
It lifts the **prepared** executable bytes, discovers control flow and makes
reachable post-call continuation addresses independent roots. These roots allow
the runtime to unwind an HLE fiber switch and resume in the middle of a function.
The native plugin exposes constant tables through `guest_aot_module_v1`; it has
no guest-registration constructor.

Failed instructions, error stubs, missing blocks, unproved atomic regions and
unapproved native imports reject the pack. Unknown runtime targets terminate via
the backend's explicit error path; there is no interpreter or JIT fallback.
The private build report records coverage, native imports, tool hashes and
module hashes. A successful pack proves only the supplied roots and static paths;
it is not proof of full game coverage.

The `--no-tso` policy relaxes ordinary guest accesses. Explicit guest atomics and
fences retain their separate ordering/atomicity implementation. Atomic regions
must be proved to contain native RMWs or be lowered to checked CAS retry loops.
Unsupported atomic shapes are rejected, rather than replaced by plain barriers.

## Code presets

Runtime executable-page patches cannot change already translated instructions.
An explicit private preset can be applied **before** lifting instead:

```bash
python3 android/scripts/aot/apply_code_patches.py \
  --boot /private/prepared/boot-linked.bin \
  --preset /private/code-preset.json --output /private/prepared-preset
```

The preset names the source boot SHA256 and lists image-relative offsets,
`expected_hex`, and equal-length `replacement_hex` values. The tool checks the
expected bytes and executable ranges, rejects overlapping patches, preserves
data/link tables, and writes a new boot identity. Both the loader and the lifter
must use this resulting boot. Patches, patterns and resulting game files stay
private.

## Build and correctness gates

```bash
BB_GUEST_BACKEND=AOT BB_NATIVE_SRT=ON WORK=/private/android \
  bash android/scripts/build_all.sh
```

This selects separate `build-aot` and `apk-aot` directories and skips FEX fetching,
compilation and linking. It also skips Xbyak, Zycore and Zydis in the Android
dependency setup. The `deps-aot` completion stamp is separate from the legacy
dependency set. It does not translate or embed a game automatically.
Generating or distributing an APK is a separate validation/release decision.

The tests use synthetic inputs only:

```bash
PS4AOT_BUNDLE=/private/aot-tools/ps4lift-build/ps4aot-bundle \
  LLVM_BIN=/usr/lib/llvm-22/bin \
  python3 -m unittest discover -s tests -p test_aot_pack.py -v
python3 tests/run_aot_lift_smoke.py \
  --work /private/aot-smoke \
  --ps4lift /private/aot-tools/ps4lift-build/ps4lift \
  --bundle /private/aot-tools/ps4lift-build/ps4aot-bundle \
  --llvm-bin /usr/lib/llvm-22/bin --ndk /opt/android-ndk-r30 \
  --atomics --floating --mixed-floating
```

The integration gate runs the real C preparer, real Remill instruction lift,
native plugin loader and guest backend. It checks guest calls, exported return
continuations, HLE dispatch, context replacement, TLS, unaligned memory and
optional locked instructions. `--floating` adds real lifted floating-point
control and conversion cases, including MXCSR rounding-mode changes; it is a
correctness check, not proof that every x87/SSE instruction or game path works.
`--mixed-floating` checks independent FCW/MXCSR controls, x87 rounding, FNINIT
and the aggregate undefined-value ABI used by EMMS. The lifter selects FCW
around instructions classified as x87 by XED and restores the original MXCSR
afterward; ordinary SSE instructions do not incur those wrapper calls.
The host integration executes the generated modules and production backend.
Android ARM64 outputs are compiled and inspected, but are not executed by this
host gate. These checks provide no Android frame-rate or energy measurements.

## Coverage limits

The backend is opt-in. A complete game requires translated modules and roots for
all reachable paths; a successful synthetic gate is not that coverage proof.
Split-granule unaligned atomic RMWs and unaligned 128-bit CAS are explicit runtime
errors. The current x87 lowering does not establish full exception/status or
precision-control conformance, and preserves the pinned EMMS tag-word limitation.
Unknown targets and unsupported operations fail explicitly. These limits must be
resolved or shown absent before treating a complete game bundle as supported.
