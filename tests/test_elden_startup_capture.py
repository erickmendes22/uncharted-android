import base64
import importlib.util
import struct
import unittest
from pathlib import Path
spec=importlib.util.spec_from_file_location("capture", Path(__file__).resolve().parents[1]/"scripts/extract_elden_startup_spirv.py")
capture=importlib.util.module_from_spec(spec)
spec.loader.exec_module(capture)

class TestCapture(unittest.TestCase):
    def test_exact_and_incomplete(self):
        data=struct.pack("<500I",0x07230203,*range(499))
        encoded=base64.b64encode(data).decode()
        parts=[encoded[i:i+384] for i in range(0,len(encoded),384)]
        lines=[f"Elden startup SPV capture: words=500 base64_chars={len(encoded)} buffers=2 images=1"]
        lines += [f"Elden startup SPV {i+1}/{len(parts)} {p}" for i,p in enumerate(parts)]
        self.assertEqual(capture.extract("\n".join(lines)),data)
        for broken in [lines[:-1],lines+[lines[-1]],[lines[0],lines[2],lines[1],*lines[3:]]]:
            with self.assertRaises(ValueError):
                capture.extract("\n".join(broken))

if __name__=="__main__":
    unittest.main()
