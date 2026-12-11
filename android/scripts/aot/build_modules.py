#!/usr/bin/env python3
"""Offline, strict AOT packer for a user's prepared BBPROBE5 image.

The executable bytes come from the prepared image, after its FS/GS/link preparation,
not from an earlier SELF. Original data remains in BBPROBE5 and is relocated by the
loader. All work/output paths must be outside the source repository: generated
bitcode, native modules, roots and manifests can contain private game material.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[3]
NAMES = ("eboot", "libc.prx", "libSceFios2.prx", "libSceNpCppWebApi.prx")
BASE = 0x400000
RUNTIME_IMPORTS = {
    "ps4rt_dispatch_call", "ps4rt_dispatch_jump", "ps4rt_dispatch_missing",
    "ps4rt_hypercall", "ps4rt_escape",
}
# Compiler/libm calls are resolved by the system loader, never by guest code or FEX.
SYSTEM_IMPORTS = {
    "memcpy", "memmove", "memset", "memcmp", "__stack_chk_fail", "__cxa_finalize",
    "__cxa_atexit", "__gmon_start__", "_ITM_registerTMCloneTable", "_ITM_deregisterTMCloneTable",
    "fegetround", "fesetround", "fetestexcept", "feclearexcept", "feraiseexcept",
    "sqrt", "sqrtf", "sqrtl", "sin", "sinf", "sinl",
    "cos", "cosf", "cosl", "tan", "tanf", "tanl", "atan", "atan2", "atanl", "atan2l",
    "log", "logf", "logl", "log2", "log2f", "log2l", "log10", "log10l", "exp", "exp2",
    "expf", "expl", "exp2f", "exp2l", "pow", "powf", "powl", "fmod", "fmodf", "fmodl",
    "remainder", "remainderf", "remainderl", "floor", "floorf", "floorl", "ceil", "ceilf", "ceill",
    "trunc", "truncf", "truncl", "round", "roundf", "roundl", "rint", "rintf", "rintl",
    "nearbyint", "nearbyintf", "nearbyintl", "fabs", "fabsf", "fabsl", "fma", "fmaf", "fmal",
}
# LLVM's host x86-64 lowering uses the explicit IEEE-quad libm name; Android
# ARM64 uses the long-double ABI instead. Do not approve a host symbol on Android.
HOST_SYSTEM_IMPORTS = {"nearbyintf128"}


def sha(path: Path) -> str:
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def private_path(path: Path) -> Path:
    path = path.resolve()
    if path == ROOT or ROOT in path.parents:
        raise ValueError("AOT outputs contain guest code and must be outside the repository")
    return path


def prepared_plan(boot: bytes) -> tuple[dict, bytes]:
    """Independent bounded parser of the preparer/loader's BBPROBE5 contract."""
    if len(boot) < 104 or boot[:8] != b"BBPROBE5":
        raise ValueError("expected a complete BBPROBE5 image")
    image_size, entry, ns, nr, nn, flags, *_ = struct.unpack_from("<11Q", boot, 8)
    if not 0 < image_size <= 512 * 1024 * 1024 or entry >= image_size or not 0 < ns <= 64:
        raise ValueError("invalid image dimensions")
    if nr > 1_000_000 or nn > 100_000 or flags & ~1:
        raise ValueError("unsupported header limits/flags")
    position = 96

    def read(n: int) -> tuple[int, ...]:
        nonlocal position
        if n < 0 or n > (len(boot) - position) // 8:
            raise ValueError("truncated boot table")
        result = struct.unpack_from(f"<{n}Q", boot, position)
        position += n * 8
        return result

    count, = read(1)
    if count >= len(NAMES):
        raise ValueError("unsupported module count")
    linked = [read(7) for _ in range(count)]
    bindings, = read(1)
    if bindings > nn:
        raise ValueError("binding count exceeds import count")
    read(bindings * 3)
    segments = [read(3) for _ in range(ns)]
    image_offset = position + nn * 128 + nr * 32
    if image_offset + image_size != len(boot):
        raise ValueError("boot length does not match its tables/image")
    modules = []
    previous = 0
    for i in range(count + 1):
        offset, size, start = (0, linked[0][0] if count else image_size, entry) if not i else linked[i - 1][:3]
        if not size or offset < previous or offset + size > image_size or not offset <= start < offset + size:
            raise ValueError("invalid module extent/entry")
        exec_ranges = []
        for begin, length, perms in segments:
            if begin + length > image_size or perms > 7:
                raise ValueError("invalid segment")
            if not length or not offset <= begin < offset + size:
                continue
            if begin + length > offset + size:
                raise ValueError("segment crosses a module extent")
            if perms & 1:
                exec_ranges.append({"offset": begin, "size": length})
        if not any(r["offset"] <= start < r["offset"] + r["size"] for r in exec_ranges):
            raise ValueError("module entry is not executable")
        modules.append({"name": NAMES[i], "path": f"aot/{NAMES[i]}.so", "offset": offset,
                        "guest_base": BASE + offset, "size": size, "entry_offset": start,
                        "exec_ranges": exec_ranges})
        previous = offset + size
    if previous != image_size:
        raise ValueError("unowned image tail")
    for begin, length, _ in segments:
        if length and not any(m["offset"] <= begin and begin + length <= m["offset"] + m["size"] for m in modules):
            raise ValueError("unowned segment")
    return {"format": "BBAOT1", "boot_sha256": hashlib.sha256(boot).hexdigest(),
            "image_base": BASE, "image_size": image_size, "modules": modules}, boot[image_offset:]


def checked_status(path: Path) -> dict:
    status = json.loads(path.read_text())
    if not status.get("strict_aot") or not status.get("accepted"):
        raise ValueError(f"lift rejected: {path.name}")
    if any(status.get(k, 1) != 0 for k in ("failed", "error", "missing", "async_hyper", "x87_stubs", "atomic_rejected_regions")):
        raise ValueError(f"unsupported paths remain: {path.name}")
    if status.get("traces", 0) <= 0:
        raise ValueError("empty native chunk")
    return status


def run(command: list[str | Path], log: Path, *, commands: list[list[str]]) -> str:
    args = [str(x) for x in command]
    commands.append(args)
    process = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    log.write_text(process.stdout)
    if process.returncode:
        raise RuntimeError(f"command failed ({process.returncode}); see {log}")
    return process.stdout


def roots(path: Path, module: dict) -> list[tuple[int, int]]:
    result = set()
    for line in path.read_text().splitlines():
        if not line.strip():
            continue
        parts = line.split()
        if len(parts) != 2:
            raise ValueError("function ranges require two hexadecimal values per line")
        address, size = (int(x, 16) for x in parts)
        if address < 0 or size <= 0 or address + size > module["size"]:
            raise ValueError("function range outside module")
        absolute = module["offset"] + address
        if not any(r["offset"] <= absolute and absolute + size <= r["offset"] + r["size"] for r in module["exec_ranges"]):
            raise ValueError("function range is not executable")
        result.add((address, size))
    entry = module["entry_offset"] - module["offset"]
    if not any(a == entry for a, _ in result):
        result.add((entry, 1))
    return sorted(result)


def build(args: argparse.Namespace) -> dict:
    work, output = private_path(args.work), private_path(args.output)
    work.mkdir(parents=True, exist_ok=True)
    output.mkdir(parents=True, exist_ok=True)
    boot = args.boot.read_bytes()
    plan, image = prepared_plan(boot)
    if json.loads(args.plan.read_text()) != plan:
        raise ValueError("sidecar does not exactly match the immutable prepared image")
    if not args.no_tso:
        raise ValueError("this backend requires explicit --no-tso (ordinary accesses only; atomics remain ordered)")
    if not 1 <= args.chunk_size <= 100_000:
        raise ValueError("invalid chunk size")
    llvm = args.llvm_bin.resolve()
    compiler = llvm / "clang"
    for binary in (args.ps4lift, args.bundle, compiler, llvm / "llvm-link", llvm / "opt", llvm / "llc"):
        if not binary.is_file() or not os.access(binary, os.X_OK):
            raise ValueError(f"missing executable: {binary}")
    commands: list[list[str]] = []
    intrinsics = work / "intrinsics.c"
    shutil.copyfile(ROOT / "android/scripts/rt/ps4rt_intrinsics.c", intrinsics)
    report = {"format": "BBAOT1", "boot_sha256": plan["boot_sha256"], "no_tso": True,
              "strict": True, "target": args.target, "modules": [], "commands": commands,
              "tools": {str(p): sha(p) for p in (args.ps4lift, args.bundle, compiler)},
              "intrinsics_sha256": sha(intrinsics)}
    if args.target == "android":
        if not args.ndk:
            raise ValueError("--ndk is required for Android")
        toolchain = args.ndk / "toolchains/llvm/prebuilt/linux-x86_64"
        linker = toolchain / "bin/aarch64-linux-android33-clang"
        if not linker.is_file():
            raise ValueError("missing Android API33 clang linker")
        target = "aarch64-unknown-linux-android33"
        target_options = [f"--target={target}", f"--sysroot={toolchain / 'sysroot'}"]
        data_layout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128-Fn32"
    else:
        linker = compiler
        target = "x86_64-unknown-linux-gnu"
        target_options = [f"--target={target}"]
        data_layout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"
    rt = work / "intrinsics.bc"
    run([compiler, *target_options, "-DPS4RT_NO_TSO", "-O2", "-fPIC", "-fno-stack-protector",
         "-emit-llvm", "-c", intrinsics, "-o", rt],
        work / "intrinsics.log", commands=commands)
    state = work / "state.bc"
    common = [f"--target_triple={target}", f"--target_datalayout={data_layout}", "--strict_aot=true"]
    run([args.ps4lift, *common, f"--state_module={state}"], work / "state.log", commands=commands)
    try:
        for module in plan["modules"]:
            name = module["name"]
            directory = work / name
            directory.mkdir(exist_ok=True)
            source_ranges = args.ranges_dir / f"{name}.ranges"
            if not source_ranges.is_file():
                source_ranges = args.ranges_dir / f"{Path(name).stem}.ranges"
            functions = roots(source_ranges, module)
            function_file, code, exec_file = directory / "functions.ranges", directory / "image.bin", directory / "executable.ranges"
            function_file.write_text("".join(f"{a:x} {n:x}\n" for a, n in functions))
            code.write_bytes(image[module["offset"]:module["offset"] + module["size"]])
            exec_file.write_text("".join(f"{r['offset'] - module['offset']:x} {r['size']:x}\n" for r in module["exec_ranges"]))
            root_file, root_status = directory / "roots.ranges", directory / "roots.json"
            lift = [args.ps4lift, *common, f"--seg={code}", "--seg_vaddr=0", f"--image={code}",
                    f"--load_base={module['guest_base']}", f"--exec_ranges={exec_file}", "--abi_dead_state=false"]
            run([*lift, f"--ranges={function_file}", f"--discover_roots={root_file}", f"--metadata={root_status}"],
                directory / "discover.log", commands=commands)
            root_rows = roots(root_file, module)
            chunks, statuses = [], []
            for first in range(0, len(root_rows), args.chunk_size):
                prefix = directory / f"chunk-{first:08d}"
                bc, status = prefix.with_suffix(".bc"), prefix.with_suffix(".json")
                run([*lift, f"--ranges={root_file}", f"--function_ranges={function_file}",
                     f"--first={first}", f"--count={args.chunk_size}", "--table_prefix=guest",
                     f"--out={bc}", f"--metadata={status}"], prefix.with_suffix(".log"), commands=commands)
                statuses.append(checked_status(status))
                chunks.append(bc)
            bundled, bundle_info = directory / "module.bc", directory / "module.json"
            command = [args.bundle, f"--out={bundled}", f"--metadata={bundle_info}", f"--name={name}",
                       f"--sha256={plan['boot_sha256']}", f"--base={module['guest_base']}",
                       f"--size={module['size']}", "--no-tso"]
            command += [f"--input={p}" for p in [state, *chunks, rt]]
            command += [f"--table={s['table_symbol']}" for s in statuses]
            run(command, directory / "bundle.log", commands=commands)
            info = json.loads(bundle_info.read_text())
            expected_roots = {module["guest_base"] + a for a, _ in root_rows}
            if not expected_roots.issubset(set(info["trace_addresses"])):
                raise ValueError("compiled module omitted an explicit root/call continuation")
            optimized, obj = directory / "module.opt.bc", directory / "module.o"
            run([llvm / "opt", "-O2", bundled, "-o", optimized], directory / "opt.log", commands=commands)
            run([llvm / "llc", "-O2", "-filetype=obj", "-relocation-model=pic", optimized, "-o", obj],
                directory / "llc.log", commands=commands)
            library = directory / f"{name}.so"
            run([linker, "-shared", "-nostartfiles", "-Wl,-z,now,-z,relro,-z,max-page-size=16384",
                 obj, "-lm", "-latomic", "-o", library], directory / "link.log", commands=commands)
            symbols = run([llvm / "llvm-nm", "-D", "--undefined-only", library], directory / "imports.log", commands=commands)
            imports = sorted({line.split()[-1].split("@")[0] for line in symbols.splitlines() if line.split()})
            allowed_system = SYSTEM_IMPORTS | (HOST_SYSTEM_IMPORTS if args.target == "host" else set())
            unknown = set(imports) - RUNTIME_IMPORTS - allowed_system
            # Compiler-generated ordered atomic helpers are system libatomic, not an x86 fallback.
            unknown = {n for n in unknown if not re.fullmatch(r"__atomic_(?:load|store|exchange|compare_exchange|fetch_(?:add|sub|and|or|xor|nand))_(?:1|2|4|8|16)", n)}
            if unknown:
                raise ValueError(f"unapproved unresolved imports: {sorted(unknown)}")
            dynamic = run([llvm / "llvm-readelf", "--dynamic", library], directory / "dynamic.log", commands=commands)
            if re.search(r"\((?:INIT|INIT_ARRAY|PREINIT_ARRAY)\)", dynamic):
                raise ValueError("module has initializers before identity validation")
            info.update({"library_sha256": sha(library), "library_bytes": library.stat().st_size,
                         "source_ranges_sha256": sha(source_ranges), "root_plan_sha256": sha(root_file),
                         "discovery": json.loads(root_status.read_text()), "chunks": statuses,
                         "imports": imports, "path": f"{name}.so"})
            report["modules"].append(info)
        # Publish the complete checked set only after every module succeeds.
        for module in report["modules"]:
            name = module["name"]
            shutil.copyfile(work / name / f"{name}.so", output / f"{name}.so")
        report["accepted"] = True
        (output / "manifest.json").write_text(json.dumps(report, indent=2) + "\n")
        return report
    finally:
        (work / "build-report.json").write_text(json.dumps(report, indent=2) + "\n")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--boot", type=Path, required=True)
    parser.add_argument("--plan", type=Path, required=True)
    parser.add_argument("--ranges-dir", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--ps4lift", type=Path, required=True)
    parser.add_argument("--bundle", type=Path, required=True)
    parser.add_argument("--llvm-bin", type=Path, required=True)
    parser.add_argument("--ndk", type=Path)
    parser.add_argument("--target", choices=("android", "host"), default="android")
    parser.add_argument("--no-tso", action="store_true")
    parser.add_argument("--chunk-size", type=int, default=256)
    args = parser.parse_args()
    try:
        result = build(args)
    except (ValueError, RuntimeError, OSError, struct.error) as error:
        print(f"AOT build rejected: {error}", file=sys.stderr)
        return 2
    print(f"PASS: {len(result['modules'])} checked AOT modules; no guest data included in APK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
