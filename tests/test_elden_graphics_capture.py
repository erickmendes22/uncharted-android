import base64
import importlib.util
import struct
import unittest
from pathlib import Path
spec=importlib.util.spec_from_file_location("graphics_capture",Path(__file__).resolve().parents[1]/"scripts/extract_elden_graphics_spirv.py")
capture=importlib.util.module_from_spec(spec)
spec.loader.exec_module(capture)

def module(stage, shader, words):
    data=struct.pack(f"<{words}I",0x07230203,*range(words-1))
    encoded=base64.b64encode(data).decode()
    parts=[encoded[i:i+384] for i in range(0,len(encoded),384)]
    lines=[f"Elden graphics SPV capture: key=1234 stage={stage} shader={shader} words={words} base64_chars={len(encoded)}"]
    lines += [f"Elden graphics SPV stage={stage} {i+1}/{len(parts)} {part}" for i,part in enumerate(parts)]
    return lines,data

class TestCapture(unittest.TestCase):
    def test_multiple(self):
        vs,vdata=module(1,"01234567",500)
        fs,fdata=module(16,"87654321",5000)
        self.assertEqual(capture.extract("\n".join(vs+fs)),
                         {"1234-1-01234567.spv":vdata,"1234-16-87654321.spv":fdata})
        for broken in [vs+fs[:-1],vs+[fs[0],fs[2],fs[1],*fs[3:]],vs+fs+fs]:
            with self.assertRaises(ValueError):
                capture.extract("\n".join(broken))

if __name__=="__main__":
    unittest.main()
