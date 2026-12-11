#!/usr/bin/env python3
"""Compile and execute real Remill AOT modules from tiny synthetic x86 inputs.

Requires the pinned offline toolchain. This is a correctness gate, not a game
benchmark. The same checked bitcode is also emitted as an Android ARM64 module
when --ndk is supplied; host execution does not imply ARM performance.
"""
from paths import ROOT
import argparse
import ctypes
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys

from test_game_prepare_aot import self_fixture, sfo_fixture
from aot_rounding_fixture import SNIPPETS as MIXED_SNIPPETS, CHECKS as MIXED_CHECKS


DRIVER = r'''
#include "guest_cpu_aot.h"
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
static unsigned checks;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr,"failed line %u: %s (%s)\n",__LINE__,#x,guest_aot_last_error()); return 1; } ++checks; } while (0)
static bool replaced;
extern "C" uint64_t ordinary(uint64_t, uint64_t value) { return value * 3; }
extern "C" uint64_t change_context(uint64_t, uint64_t) {
    GuestContext context{};
    if (!guest_context_get(&context)) std::abort();
    context.gpr[GUEST_RAX] = 37;
    replaced = guest_context_set(&context) == 1;
    return 999; // The resumed context must win over this host return value.
}
int main(int argc, char** argv) {
    if (argc != 6) return 2;
    const char* names[] = {"eboot","libc.prx","libSceFios2.prx"};
    CHECK(guest_cpu_init() == 0);
    for (unsigned i=0;i<3;++i) {
        const auto path=std::string(argv[1])+"/"+names[i]+".so";
        CHECK(guest_aot_load_module(path.c_str(),names[i],argv[2],0x400000+i*65536,
                                   std::strtoull(argv[3+i],nullptr,10)) == 0);
    }
    CHECK(guest_aot_has_entry(0x400015)); // Direct call's continuation, not an FDE function.
    CHECK(guest_aot_has_entry(0x400082)); // Indirect HLE call's continuation.
    uint64_t args[]={7,9};
    CHECK(guest_call(0x400010,args,2) == 21);
    alignas(16) unsigned char storage[32]{};
    uint64_t initial=29, stored=0;
    std::memcpy(storage+1,&initial,8);
    args[0]=reinterpret_cast<uintptr_t>(storage+1); args[1]=13;
    CHECK(guest_call(0x400060,args,2) == 42);
    std::memcpy(&stored,storage+1,8);
    CHECK(stored == 42); // Real unaligned Remill read/write, not a stub.
    args[0]=guest_host_function(reinterpret_cast<const void*>(ordinary),"ordinary",GUEST_ABI_SYSV);
    args[1]=11;
    CHECK(args[0]); CHECK(guest_call(0x400080,args,2) == 40);
    args[0]=guest_host_function(reinterpret_cast<const void*>(change_context),"change_context",GUEST_ABI_SYSV);
    CHECK(guest_call(0x400080,args,2) == 44); CHECK(replaced);
    uint64_t tls_value=0x1234567890abcdef;
    guest_set_gs_base(reinterpret_cast<uintptr_t>(&tls_value));
    CHECK(guest_call(0x4000a0,nullptr,0) == tls_value);
    CHECK(guest_call(0x410010,nullptr,0) == 0);
    CHECK(guest_call(0x420010,nullptr,0) == 0);
    // ATOMIC_CHECKS
    // FLOATING_CHECKS
    // MIXED_FLOATING_CHECKS
    std::printf("PASS: %u real lifted/runtime checks\n",checks);
}
'''

ATOMIC_CHECKS = r'''
    alignas(16) uint64_t counter=10;
    uint64_t atomic_args[]={reinterpret_cast<uintptr_t>(&counter),3,0};
    CHECK(guest_call(0x4000c0,atomic_args,3)==11 && counter==11);
    CHECK(guest_call(0x4000e0,atomic_args,3)==10 && counter==10);
    CHECK(guest_call(0x400100,atomic_args,3)==13 && counter==13);
    CHECK(guest_call(0x400120,atomic_args,3)==uint64_t(-13) && counter==uint64_t(-13));
    CHECK(guest_call(0x400120,atomic_args,3)==13 && counter==13);
    atomic_args[1]=5;
    CHECK(guest_call(0x400140,atomic_args,3)==13 && counter==18);
    atomic_args[1]=1;
    CHECK(guest_call(0x400160,atomic_args,3)==1 && counter==18);
    atomic_args[1]=2;
    CHECK(guest_call(0x400160,atomic_args,3)==0 && counter==22);
    atomic_args[1]=31; atomic_args[2]=22;
    CHECK(guest_call(0x400180,atomic_args,3)==22 && counter==31);
    atomic_args[1]=99; atomic_args[2]=0;
    CHECK(guest_call(0x400180,atomic_args,3)==31 && counter==31);
    counter=0;
    std::thread writers[4];
    for(auto& writer:writers)writer=std::thread([&]{
        const uint64_t address=reinterpret_cast<uintptr_t>(&counter);
        for(unsigned i=0;i<400;++i)(void)guest_call(0x4000c0,&address,1);
    });
    for(auto& writer:writers)writer.join();
    CHECK(counter==1600);
    alignas(16) unsigned char unaligned[32];std::memset(unaligned,0xa5,sizeof(unaligned));
    uint64_t value=33;std::memcpy(unaligned+1,&value,8);
    const uint64_t address=reinterpret_cast<uintptr_t>(unaligned+1);
    CHECK(guest_call(0x4000c0,&address,1)==34);
    std::memcpy(&value,unaligned+1,8);
    CHECK(value==34 && unaligned[0]==0xa5 && unaligned[9]==0xa5);
    const uint64_t crossing=reinterpret_cast<uintptr_t>(unaligned+9);
    CHECK(guest_aot_call_checked(0x4000c0,&crossing,1,nullptr).status==7);
    alignas(16) uint64_t wide_pair[2]={17,29};
    uint64_t wide_operands[4]={17,29,31,41};
    const uint64_t wide_args[]={reinterpret_cast<uintptr_t>(wide_pair),reinterpret_cast<uintptr_t>(wide_operands)};
    CHECK(guest_call(0x400300,wide_args,2)==1);
    CHECK(wide_pair[0]==31 && wide_pair[1]==41);
    CHECK(guest_call(0x400300,wide_args,2)==0);
    CHECK(wide_pair[0]==31 && wide_pair[1]==41);
'''

FLOATING_CHECKS = r'''
    struct FloatingInput { uint32_t mxcsr; float value; } input;
    const int expected[2][4]={{2,1,2,1},{-2,-2,-1,-1}};
    for(unsigned sign=0;sign<2;++sign)for(unsigned mode=0;mode<4;++mode) {
        input.mxcsr=0x1f80|(mode<<13);input.value=sign?-1.5f:1.5f;
        uint32_t saved_mxcsr=0;
        uint64_t floating_args[]={reinterpret_cast<uintptr_t>(&input),reinterpret_cast<uintptr_t>(&saved_mxcsr)};
        CHECK(uint32_t(guest_call(0x4001c0,floating_args,2))==uint32_t(expected[sign][mode]));
        CHECK(((saved_mxcsr>>13)&3)==mode);
    }
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--ps4lift", type=Path, required=True)
    parser.add_argument("--bundle", type=Path, required=True)
    parser.add_argument("--llvm-bin", type=Path, required=True)
    parser.add_argument("--ndk", type=Path)
    parser.add_argument("--atomics", action="store_true", help="also lift and execute seven real LOCK instruction forms")
    parser.add_argument("--floating", action="store_true", help="also verify real LDMXCSR, CVTSS2SI and STMXCSR in all four rounding modes")
    parser.add_argument("--mixed-floating", action="store_true", help="also verify independent x87 FCW and SSE MXCSR controls")
    args = parser.parse_args()
    work = args.work.resolve()
    if work == ROOT or ROOT in work.parents:
        raise ValueError("integration outputs must be outside the repository")
    work.mkdir(parents=True, exist_ok=True)
    commands = []

    def run(cmd, name):
        command = [str(x) for x in cmd]
        commands.append(command)
        result = subprocess.run(command, capture_output=True, text=True)
        (work / f"{name}.log").write_text(result.stdout + result.stderr)
        (work / "commands.json").write_text(json.dumps(commands, indent=2))
        if result.returncode:
            raise RuntimeError(f"{name} failed ({result.returncode}); see {work / (name + '.log')}")
        return result.stdout

    library = work / "prepare.so"
    run([os.environ.get("CC", "cc"), "-std=c11", "-O2", "-fPIC", "-shared",
         ROOT / "src/game_prepare.c", "-o", library], "prepare-compile")
    lib = ctypes.CDLL(str(library))
    lib.game_prepare.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p,
                                 ctypes.c_bool, ctypes.c_void_p, ctypes.c_size_t]
    game, prepared, ranges = work / "game", work / "prepared", work / "ranges"
    (game / "sce_module").mkdir(parents=True, exist_ok=True)
    (game / "sce_sys").mkdir(exist_ok=True)
    prepared.mkdir(exist_ok=True)
    ranges.mkdir(exist_ok=True)
    main_image = bytearray(self_fixture("main"))
    # Payload starts at 1024 in the deliberately small synthetic SELF fixture.
    snippets = {16: "e81b0000004883c005c3", 48: "488d0437c3",
                96: "488b074801f0488907c3", 128: "ffd74883c007c3",
                160: "65488b042500000000c3"}
    if args.atomics:
        snippets.update({192: "f048ff07488b07c3", 224: "f048ff0f488b07c3",
                         256: "f0480137488b07c3", 288: "f048f71f488b07c3",
                         320: "f0480fc1374889f0c3", 352: "f0480fab370f92c00fb6c0c3",
                         384: "4889d0f0480fb137c3",
                         768: "53488b06488b5608488b5e10488b4e18f0480fc70f0f94c00fb6c05bc3"})
    if args.floating:
        snippets[448]="0fae17f30f104704f30f2dc00fae1ec3"
    if args.mixed_floating:
        snippets.update(MIXED_SNIPPETS)
    for address, code in snippets.items():
        data = bytes.fromhex(code)
        main_image[1024 + address:1024 + address + len(data)] = data
    (game / "eboot.bin").write_bytes(main_image)
    (ranges / "eboot.ranges").write_text("".join(f"{a:x} {len(bytes.fromhex(c)):x}\n" for a,c in snippets.items()))
    for name, kind in (("libc.prx", "libc"), ("libSceFios2.prx", "fios")):
        (game / "sce_module" / name).write_bytes(self_fixture(kind))
        (ranges / f"{name}.ranges").write_text("10 3\n")
    (game / "sce_sys/param.sfo").write_bytes(sfo_fixture())
    error = ctypes.create_string_buffer(512)
    if lib.game_prepare(os.fsencode(game), b"eboot.bin", os.fsencode(prepared), False, error, len(error)):
        raise RuntimeError(error.value.decode())
    plan = json.loads((prepared / "boot-aot.json").read_text())
    common = [sys.executable, ROOT / "android/scripts/aot/build_modules.py",
              "--boot", prepared / "boot-linked.bin", "--plan", prepared / "boot-aot.json",
              "--ranges-dir", ranges, "--ps4lift", args.ps4lift, "--bundle", args.bundle,
              "--llvm-bin", args.llvm_bin, "--chunk-size", "2", "--no-tso"]
    run([*common, "--target", "host", "--work", work / "host-build", "--output", work / "host-modules"], "host-lift-pack")
    driver = work / "driver.cpp"
    driver.write_text(DRIVER.replace("// ATOMIC_CHECKS", ATOMIC_CHECKS if args.atomics else "")
        .replace("// FLOATING_CHECKS", FLOATING_CHECKS if args.floating else "")
        .replace("// MIXED_FLOATING_CHECKS", MIXED_CHECKS if args.mixed_floating else ""))
    binary = work / "driver"
    run([os.environ.get("CXX", "c++"), "-std=c++20", "-O2", "-pthread", "-rdynamic",
         "-I", ROOT / "src", ROOT / "src/guest_cpu_aot.cpp", driver, "-ldl", "-o", binary], "driver-compile")
    result = run([binary, work / "host-modules", plan["boot_sha256"],
                  *(str(m["size"]) for m in plan["modules"])], "driver-execute")
    if args.ndk:
        run([*common, "--target", "android", "--ndk", args.ndk,
             "--work", work / "android-build", "--output", work / "android-modules"], "android-lift-pack")
    report = {"passed": True, "host_execution": result.strip(), "android_modules_built": bool(args.ndk),
              "synthetic": True, "boot_sha256": plan["boot_sha256"], "sources": {}}
    for source in (ROOT / "src/guest_cpu_aot.cpp", ROOT / "src/guest_cpu_aot.h",
                   ROOT / "android/tools/ps4lift/ps4lift.cpp",
                   ROOT / "android/tools/ps4lift/aot_atomic_lowering.h",
                   ROOT / "android/tools/ps4lift/aot_x87_rounding.h",
                   ROOT / "android/tools/ps4lift/aot_undefined_values.h",
                   ROOT / "android/scripts/rt/ps4rt_intrinsics.c",
                   ROOT / "tests/run_aot_lift_smoke.py", ROOT / "tests/aot_rounding_fixture.py"):
        report["sources"][str(source)] = hashlib.sha256(source.read_bytes()).hexdigest()
    (work / "RESULT.json").write_text(json.dumps(report, indent=2) + "\n")
    print(result.strip())
    if args.ndk:
        print("PASS: Android ARM64 modules compiled and checked; not executed here")


if __name__ == "__main__":
    main()
