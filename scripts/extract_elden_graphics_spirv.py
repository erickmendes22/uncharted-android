#!/usr/bin/env python3
"""Extract bounded failure-only graphics SPIR-V modules; reject partial captures."""
import argparse
import base64
import re
import struct
from pathlib import Path

HEADER = re.compile(r"Elden graphics SPV capture: key=([0-9a-f]+) stage=(\d+) shader=([0-9a-f]+) words=(\d+) base64_chars=(\d+)")
PART = re.compile(r"Elden graphics SPV stage=(\d+) (\d+)/(\d+) ([A-Za-z0-9+/=]+)")

def extract(log: str) -> dict[str, bytes]:
    headers = list(HEADER.finditer(log))
    if not headers:
        raise ValueError("no graphics module capture")
    modules = {}
    for i, header in enumerate(headers):
        key, stage, shader, words, chars = header.groups()
        words, chars = int(words), int(chars)
        if chars == 0:
            continue  # bounded-out, unavailable or malformed module
        if not 5 <= words <= 16384 or chars != 4 * ((words * 4 + 2) // 3):
            raise ValueError("invalid module size")
        end = headers[i+1].start() if i+1 < len(headers) else len(log)
        parts = list(PART.finditer(log[header.end():end]))
        total = (chars + 383) // 384
        if len(parts) != total:
            raise ValueError("incomplete module")
        payload = []
        for index, part in enumerate(parts, 1):
            st, j, n, data = part.groups()
            if st != stage or int(j) != index or int(n) != total:
                raise ValueError("misordered module chunks")
            payload.append(data)
        joined = "".join(payload)
        if len(joined) != chars:
            raise ValueError("truncated module")
        data = base64.b64decode(joined, validate=True)
        if len(data) != words * 4 or struct.unpack_from("<I", data)[0] != 0x07230203:
            raise ValueError("invalid SPIR-V module")
        name = f"{key}-{stage}-{shader}.spv"
        if name in modules:
            raise ValueError("duplicate module")
        modules[name] = data
    if not modules:
        raise ValueError("all modules missing")
    return modules

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    data = extract(args.log.read_text(errors="replace"))
    args.directory.mkdir(parents=True, exist_ok=True)
    for name, module in data.items():
        (args.directory / name).write_bytes(module)
