#!/usr/bin/env python3
"""Extract the one bounded failure-only startup SPIR-V capture from an exported log."""
import argparse
import base64
import re
import struct
from pathlib import Path

def extract(log: str) -> bytes:
    headers = list(re.finditer(r"Elden startup SPV capture: words=(\d+) base64_chars=(\d+)", log))
    if len(headers) != 1:
        raise ValueError("expected one complete startup capture")
    header = headers[0]
    words, chars = map(int, header.groups())
    if not 5 <= words <= 4096 or chars != 4 * ((words * 4 + 2) // 3):
        raise ValueError("missing or invalid capture size")
    parts = list(re.finditer(r"Elden startup SPV (\d+)/(\d+) ([A-Za-z0-9+/=]+)", log[header.end():]))
    total = (chars + 383) // 384
    if len(parts) != total:
        raise ValueError("incomplete capture")
    chunks = []
    for expected, part in enumerate(parts, 1):
        index, count, payload = part.groups()
        if int(index) != expected or int(count) != total:
            raise ValueError("misordered or duplicate capture chunk")
        chunks.append(payload)
    encoded = "".join(chunks)
    if len(encoded) != chars:
        raise ValueError("truncated capture")
    data = base64.b64decode(encoded, validate=True)
    if len(data) != words * 4 or struct.unpack_from("<I", data)[0] != 0x07230203:
        raise ValueError("invalid SPIR-V capture")
    return data

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    args.output.write_bytes(extract(args.log.read_text(errors="replace")))
