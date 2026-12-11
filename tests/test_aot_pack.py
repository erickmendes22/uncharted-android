"""AOT pack identity, unsupported-path rejection and native LLVM bundle gates.

No game bytes are used. Set PS4AOT_BUNDLE and LLVM_BIN to run the native bundle
gate as well as the preparer/parser tests. The full Remill lift is a separate
offline integration test because it needs the pinned semantics installation.
"""
from paths import ROOT
import ctypes
import importlib.util
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from test_game_prepare_aot import self_fixture, sfo_fixture

spec = importlib.util.spec_from_file_location("aot_pack", ROOT / "android/scripts/aot/build_modules.py")
pack = importlib.util.module_from_spec(spec)
spec.loader.exec_module(pack)
sys.modules["build_modules"] = pack
patch_spec = importlib.util.spec_from_file_location("aot_patches", ROOT / "android/scripts/aot/apply_code_patches.py")
patches = importlib.util.module_from_spec(patch_spec)
patch_spec.loader.exec_module(patches)


class AotPackTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.directory = tempfile.TemporaryDirectory(prefix="bb-aot-pack-")
        cls.root = Path(cls.directory.name)
        library = cls.root / "prepare.so"
        subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-O2", "-fPIC", "-shared",
                        str(ROOT / "src/game_prepare.c"), "-o", str(library)],
                       check=True, capture_output=True, timeout=30)
        lib = ctypes.CDLL(str(library))
        lib.game_prepare.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p,
                                     ctypes.c_bool, ctypes.c_void_p, ctypes.c_size_t]
        game, prepared = cls.root / "game", cls.root / "prepared"
        (game / "sce_module").mkdir(parents=True)
        (game / "sce_sys").mkdir()
        prepared.mkdir()
        (game / "eboot.bin").write_bytes(self_fixture("main"))
        for name, kind in (("libc.prx", "libc"), ("libSceFios2.prx", "fios")):
            (game / "sce_module" / name).write_bytes(self_fixture(kind))
        (game / "sce_sys/param.sfo").write_bytes(sfo_fixture())
        error = ctypes.create_string_buffer(512)
        if lib.game_prepare(os.fsencode(game), b"eboot.bin", os.fsencode(prepared), False,
                            error, len(error)):
            raise AssertionError(error.value)
        cls.boot = (prepared / "boot-linked.bin").read_bytes()
        cls.manifest = json.loads((prepared / "boot-aot.json").read_text())

    @classmethod
    def tearDownClass(cls):
        cls.directory.cleanup()

    def test_real_preparer_identity_and_ranges(self):
        plan, image = pack.prepared_plan(self.boot)
        self.assertEqual(plan, self.manifest)
        self.assertEqual(len(image), plan["image_size"])
        self.assertEqual(image[128], 0x65)  # Prepared FS -> GS instruction, not original SELF.
        for module in plan["modules"]:
            path = self.root / f"{module['name']}.ranges"
            path.write_text("10 3\n40 1\n60 1\n")
            self.assertEqual(pack.roots(path, module), [(16, 3), (64, 1), (96, 1)])
            path.write_text("1000 1\n")  # RW data is not an executable root.
            with self.assertRaises(ValueError):
                pack.roots(path, module)

    def test_truncation_extent_count_and_identity_changes(self):
        for end in (0, 8, 95, 103, 111, len(self.boot) - 1):
            with self.subTest(end=end), self.assertRaises(ValueError):
                pack.prepared_plan(self.boot[:end])
        for offset, value in ((8, 0), (24, 65), (96, 4), (104, 1), (112, 2**63)):
            corrupted = bytearray(self.boot)
            struct.pack_into("<Q", corrupted, offset, value)
            with self.subTest(offset=offset), self.assertRaises(ValueError):
                pack.prepared_plan(bytes(corrupted))
        changed = bytearray(self.boot)
        changed[-1] ^= 1
        self.assertNotEqual(pack.prepared_plan(bytes(changed))[0]["boot_sha256"],
                            self.manifest["boot_sha256"])
        with self.assertRaises(ValueError):
            pack.private_path(ROOT / "generated-guest")

    def test_unsupported_and_empty_chunks_fail_closed(self):
        status = dict(strict_aot=True, accepted=True, traces=3, failed=0, error=0,
                      missing=0, async_hyper=0, x87_stubs=0, atomic_rejected_regions=0)
        path = self.root / "chunk.json"
        path.write_text(json.dumps(status))
        self.assertEqual(pack.checked_status(path), status)
        for field in ("failed", "error", "missing", "async_hyper", "x87_stubs", "atomic_rejected_regions"):
            with self.subTest(field=field):
                path.write_text(json.dumps({**status, field: 1}))
                with self.assertRaises(ValueError):
                    pack.checked_status(path)
        for update in ({"strict_aot": False}, {"accepted": False}, {"traces": 0}):
            path.write_text(json.dumps({**status, **update}))
            with self.assertRaises(ValueError):
                pack.checked_status(path)

    def test_code_presets_precede_identity_and_preserve_data(self):
        preset = {"boot_sha256": self.manifest["boot_sha256"], "patches": [
            {"offset": 16, "expected_hex": "31c0", "replacement_hex": "31d2"}]}
        modified = patches.patched_image(self.boot, preset)
        before_plan, before = pack.prepared_plan(self.boot)
        after_plan, after = pack.prepared_plan(modified)
        self.assertEqual(before[:16], after[:16])
        self.assertEqual(before[18:], after[18:])
        self.assertNotEqual(before_plan["boot_sha256"], after_plan["boot_sha256"])
        self.assertEqual(before_plan["modules"], after_plan["modules"])
        for bad in ({**preset, "boot_sha256": "0" * 64},
                    {**preset, "patches": preset["patches"] * 2},
                    {**preset, "patches": [{"offset": 4096, "expected_hex": "00", "replacement_hex": "01"}]},
                    {**preset, "patches": [{"offset": 16, "expected_hex": "c0", "replacement_hex": "90"}]}):
            with self.assertRaises(ValueError):
                patches.patched_image(self.boot, bad)

    @unittest.skipUnless(os.environ.get("PS4AOT_BUNDLE") and os.environ.get("LLVM_BIN"),
                         "LLVM22 native bundle tools not selected")
    def test_real_llvm_bundle_getter_and_constructor_rejection(self):
        llvm = Path(os.environ["LLVM_BIN"])
        source = self.root / "traces.c"
        source.write_text('''
#include "guest_cpu_aot.h"
const GuestAotStateLayout guest_aot_state_layout = {1,sizeof(GuestAotStateLayout),512,16};
struct Memory* trace(struct State* s, uint64_t pc, struct Memory* m) { (void)s;(void)pc;return m; }
const GuestAotTrace fixture_traces[] = {{0x400010,trace},{0x400020,trace}};
''')
        bitcode, bundled = self.root / "traces.bc", self.root / "bundle.bc"
        subprocess.run([str(llvm / "clang"), "-O2", "-fPIC", "-emit-llvm", "-c", str(source),
                        "-I", str(ROOT / "src"), "-o", str(bitcode)], check=True, capture_output=True)
        command = [os.environ["PS4AOT_BUNDLE"], f"--input={bitcode}", "--table=fixture_traces",
                   f"--out={bundled}", f"--metadata={self.root / 'bundle.json'}", "--name=synthetic",
                   f"--sha256={'a' * 64}", "--base=4194304", "--size=4096", "--no-tso"]
        subprocess.run(command, check=True, capture_output=True)
        report = json.loads((self.root / "bundle.json").read_text())
        self.assertEqual(report["trace_addresses"], [0x400010, 0x400020])
        library = self.root / "bundle.so"
        subprocess.run([str(llvm / "clang"), "-shared", "-nostartfiles", str(bundled), "-o", str(library)],
                       check=True, capture_output=True)
        module = ctypes.CDLL(str(library))
        module.guest_aot_module_v1.restype = ctypes.c_void_p
        pointer = module.guest_aot_module_v1()
        self.assertTrue(pointer)
        self.assertEqual(struct.unpack("<4I", ctypes.string_at(pointer, 16)), (1, 72, 3, 0))
        # An initializer is rejected by the real LLVM packer, before linking/loading.
        source.write_text(source.read_text() + '\n__attribute__((constructor)) void startup(void) { trace(0,0,0); }\n')
        subprocess.run([str(llvm / "clang"), "-O0", "-fPIC", "-emit-llvm", "-c", str(source),
                        "-I", str(ROOT / "src"), "-o", str(bitcode)], check=True, capture_output=True)
        self.assertNotEqual(subprocess.run(command, capture_output=True).returncode, 0)


if __name__ == "__main__":
    unittest.main()
