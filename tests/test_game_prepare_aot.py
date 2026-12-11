"""Real C SELF -> linked BBPROBE5 preparation and AOT identity, without game data.

The small inputs contain ordinary x86 return instructions, FS loads, a linked
function import, absolute/base relocations, PRX TLS relocations and procparam.
No translated instruction or GPU execution is simulated by this gate.
"""
from paths import ROOT
import ctypes
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest


def self_fixture(kind):
    strings = bytearray(b'\0')

    def string(text):
        pos = len(strings)
        strings.extend(text.encode('ascii') + b'\0')
        return pos

    lib_name = string('libc')
    init_name = string('bzQExy189ZI#B#B')
    export_name = string('fixture#B#B')
    absolute_name = string('absolute#B#B')
    symbols = [(0, 0, 0, 0, 0), (0, 3, 1, 0, 0)]
    if kind == 'main':
        symbols.extend([(export_name, 0x12, 0, 0, 0),
                        (absolute_name, 0x11, 0xfff1, 0x11223344, 8)])
        relocs = [(4096, 8, 16), (4104, (2 << 32) | 6, 0),
                  (4112, (3 << 32) | 1, 8)]
    elif kind == 'libc':
        symbols.extend([(init_name, 0x12, 1, 64, 1),
                        (export_name, 0x12, 1, 96, 1)])
        relocs = [(4096, 8, 96), (4104, (1 << 32) | 16, 0)]
    else:
        relocs = [(4096, 8, 16), (4104, (1 << 32) | 16, 0)]

    blob = bytearray(strings)
    blob.extend(bytes((-len(blob)) % 16))
    symoff = len(blob)
    for name, info, section, value, size in symbols:
        blob.extend(struct.pack('<IBBHQQ', name, info, 0, section, value, size))
    reloff = len(blob)
    for target, info, addend in relocs:
        blob.extend(struct.pack('<QQq', target, info, addend))
    tags = [(0x61000035, 0), (0x61000037, len(strings)),
            (0x61000039, symoff), (0x6100003f, len(symbols) * 24),
            (0x61000029, reloff), (0x6100002d, len(relocs) * 24),
            (0x6100002f, len(blob)), (0x61000031, 0),
            (0x61000013, (1 << 48) | (1 << 32) | lib_name),
            (0x6100000d, (1 << 48) | (1 << 32) | lib_name), (12, 16), (0, 0)]
    dynamic = b''.join(struct.pack('<QQ', *t) for t in tags)
    code = bytearray(4096)
    code[16:19] = b'\x31\xc0\xc3'
    code[64] = code[96] = 0xc3
    fs_load = bytes.fromhex('64488b042500000000')
    code[128:137] = fs_load
    data = bytearray(4096)
    data[128:136] = struct.pack('<Q', 64)
    data[256:260] = b'TLS!'
    data[512:521] = fs_load  # The same bytes outside code must not be rewritten.
    payloads = [bytes(code), bytes(data), bytes(blob), dynamic]
    ph = [(1, 5, 0x1000, 0, 0, len(code), 4096, 4096),
          (1, 6, 0x2000, 4096, 0, len(data), 4096, 4096),
          (0x61000000, 4, 0x3000, 0, 0, len(blob), 0, 16),
          (2, 4, 0x4000, 0, 0, len(dynamic), len(dynamic), 8),
          (0x61000001, 4, 0x2080, 4096 + 128, 0, 64, 64, 8),
          (7, 4, 0x2100, 4096 + 256, 0, 4, 16, 16)]
    elf = struct.pack('<16sHHIQQQIHHHHHH', b'\x7fELF\x02\x01\x01\x09',
                      0xfe10 if kind == 'main' else 0xfe18, 62, 1, 16, 64, 0, 0,
                      64, 56, len(ph), 0, 0, 0)
    elf += b''.join(struct.pack('<IIQQQQQQ', *p) for p in ph)
    result = bytearray(1024)
    result[:4] = b'O\x15=\x1d'
    struct.pack_into('<H', result, 24, len(payloads))
    at = 1024
    for i, part in enumerate(payloads):
        struct.pack_into('<QQQQ', result, 32 + i * 32, 0x800 | (i << 20), at, len(part), len(part))
        result.extend(part)
        at += len(part)
    elf_at = 32 + len(payloads) * 32
    result[elf_at:elf_at + len(elf)] = elf
    return bytes(result)


def sfo_fixture():
    key, value = b'TITLE\0', b'Synthetic AOT fixture\0'
    return (struct.pack('<4sIIII', b'\0PSF', 0x101, 36, 36 + len(key), 1)
            + struct.pack('<HHIII', 0, 0x204, len(value), len(value), 0) + key + value)


class NativePrepareAotTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.build = tempfile.TemporaryDirectory(prefix='bb-prepare-aot-')
        library = Path(cls.build.name) / 'prepare.so'
        subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                        '-fPIC', '-shared', str(ROOT / 'src/game_prepare.c'), '-o', str(library)],
                       check=True, capture_output=True, text=True, timeout=30)
        cls.lib = ctypes.CDLL(str(library))
        cls.lib.game_prepare.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p,
                                         ctypes.c_bool, ctypes.c_void_p, ctypes.c_size_t]
        cls.lib.game_prepare.restype = ctypes.c_int

    @classmethod
    def tearDownClass(cls):
        cls.build.cleanup()

    def test_native_preparer_manifest_hash_and_real_link_relocations(self):
        for web in (False, True):
            with self.subTest(web_api=web), tempfile.TemporaryDirectory() as tmp:
                game, out = Path(tmp) / 'game', Path(tmp) / 'prepared'
                (game / 'sce_module').mkdir(parents=True)
                (game / 'sce_sys').mkdir()
                out.mkdir()
                (game / 'eboot.bin').write_bytes(self_fixture('main'))
                for name, kind in [('libc.prx', 'libc'), ('libSceFios2.prx', 'fios'),
                                   ('libSceNpCppWebApi.prx', 'web')]:
                    (game / 'sce_module' / name).write_bytes(self_fixture(kind))
                (game / 'sce_sys/param.sfo').write_bytes(sfo_fixture())
                error = ctypes.create_string_buffer(512)
                status = self.lib.game_prepare(os.fsencode(game), b'eboot.bin', os.fsencode(out),
                                               web, error, len(error))
                self.assertEqual(status, 0, error.value.decode())
                boot = (out / 'boot-linked.bin').read_bytes()
                manifest = json.loads((out / 'boot-aot.json').read_text())
                self.assertEqual(manifest['format'], 'BBAOT1')
                self.assertEqual(manifest['boot_sha256'], hashlib.sha256(boot).hexdigest())
                magic, size, entry, ns, nr, nn, flags, procparam, tls_at, tls_file, tls_mem, tls_align = struct.unpack_from('<8s11Q', boot)
                self.assertEqual(magic, b'BBPROBE5')
                self.assertEqual(flags, 1)
                self.assertEqual((entry, procparam, tls_at, tls_file, tls_mem, tls_align),
                                 (16, 4096 + 128, 4096 + 256, 4, 16, 16))
                nm, = struct.unpack_from('<Q', boot, 96)
                self.assertEqual(nm, 3 if web else 2)
                modules = [struct.unpack_from('<7Q', boot, 104 + i * 56) for i in range(nm)]
                self.assertEqual(len(manifest['modules']), nm + 1)
                self.assertEqual(manifest['image_size'], size)
                pos = 104 + nm * 56
                nb, = struct.unpack_from('<Q', boot, pos)
                pos += 8
                self.assertEqual(nb, 1)
                self.assertEqual(struct.unpack_from('<3Q', boot, pos), (0, 65536 + 96, 1))
                pos += nb * 24
                segments = [struct.unpack_from('<3Q', boot, pos + i * 24) for i in range(ns)]
                pos += ns * 24
                self.assertEqual(nn, 1)
                self.assertEqual(boot[pos:pos + 128].rstrip(b'\0'), b'fixture#q#q')
                pos += nn * 128
                relocs = [struct.unpack_from('<4Q', boot, pos + i * 32) for i in range(nr)]
                self.assertIn((4096, 0, 16, 0), relocs)
                self.assertIn((4104, 1, 0, 0), relocs)
                pos += nr * 32
                image = boot[pos:]
                self.assertEqual(len(image), size)
                self.assertEqual(struct.unpack_from('<Q', image, 4112)[0], 0x1122334c)
                for i, m in enumerate(manifest['modules']):
                    base = i * 65536
                    self.assertEqual(m['offset'], base)
                    self.assertEqual(m['guest_base'], 0x400000 + base)
                    self.assertEqual(m['entry_offset'], base + 16)
                    self.assertEqual(m['exec_ranges'], [{'offset': base, 'size': 4096}])
                    self.assertIn((base, 4096, 5), segments)
                    self.assertEqual(image[base + 128], 0x65)
                    self.assertEqual(image[base + 4096 + 512], 0x64)
                    self.assertEqual(image[base + 4096 + 256:base + 4096 + 260], b'TLS!')
                    if i:
                        self.assertEqual(m['size'], modules[i - 1][1])
                        self.assertEqual(struct.unpack_from('<Q', image, base + 4104)[0], i + 1)
                        self.assertIn((base + 4096, 0, base + (96 if i == 1 else 16), 0), relocs)
                self.assertEqual(manifest['modules'][0]['size'], modules[0][0])
                self.assertEqual((out / 'content.bin').read_bytes()[:8], b'BBCONT01')
                # Changing a link-table byte changes identity even with identical image bytes.
                changed = bytearray(boot)
                changed[40] ^= 1
                self.assertNotEqual(manifest['boot_sha256'], hashlib.sha256(changed).hexdigest())


if __name__ == '__main__':
    unittest.main()
