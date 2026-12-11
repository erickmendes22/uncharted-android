#!/usr/bin/env python3
"""Apply an explicit private code preset BEFORE AOT lifting and image hashing.

Input JSON: {"boot_sha256": "...", "patches": [{"offset": 16,
"expected_hex": "...", "replacement_hex": "..."}]}. Offsets refer to the
linked image, not the BBPROBE header. Equal-size expected-byte patches only;
tables, relocations and data are preserved. The loader receives this output
boot and its matching modules, so it never patches already translated code.
"""
import argparse
import hashlib
import json
from pathlib import Path
import sys
from build_modules import prepared_plan, private_path


def patched_image(boot: bytes, preset: dict) -> bytes:
    plan, image = prepared_plan(boot)
    if preset.get("boot_sha256") != plan["boot_sha256"]:
        raise ValueError("preset targets a different prepared image")
    patches = preset.get("patches")
    if not isinstance(patches, list) or not patches:
        raise ValueError("preset must contain explicit patches")
    checked = []
    for item in patches:
        start = item.get("offset")
        if not isinstance(start, int) or isinstance(start, bool) or start < 0:
            raise ValueError("invalid patch offset")
        expected, replacement = bytes.fromhex(item["expected_hex"]), bytes.fromhex(item["replacement_hex"])
        if not expected or len(expected) != len(replacement) or start + len(expected) > len(image):
            raise ValueError("patch changes size or exceeds image")
        if not any(r["offset"] <= start and start + len(expected) <= r["offset"] + r["size"]
                   for module in plan["modules"] for r in module["exec_ranges"]):
            raise ValueError("code preset must remain inside one executable segment")
        if image[start:start + len(expected)] != expected:
            raise ValueError("expected instruction bytes differ")
        checked.append((start, replacement))
    checked.sort()
    for (start, replacement), (next_start, _) in zip(checked, checked[1:]):
        if start + len(replacement) > next_start:
            raise ValueError("overlapping patches")
    result = bytearray(boot)
    image_offset = len(boot) - len(image)
    for start, replacement in checked:
        result[image_offset + start:image_offset + start + len(replacement)] = replacement
    return bytes(result)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--boot", type=Path, required=True)
    parser.add_argument("--preset", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    try:
        output = private_path(args.output)
        output.mkdir(parents=True, exist_ok=True)
        original = args.boot.read_bytes()
        preset = json.loads(args.preset.read_text())
        result = patched_image(original, preset)
        plan, _ = prepared_plan(result)
        (output / "boot-linked.bin").write_bytes(result)
        (output / "boot-aot.json").write_text(json.dumps(plan, indent=2) + "\n")
        (output / "code-preset.json").write_text(json.dumps({"source_sha256": hashlib.sha256(original).hexdigest(),
            "result_sha256": plan["boot_sha256"], "preset": preset}, indent=2) + "\n")
    except (ValueError, OSError, KeyError, TypeError) as error:
        print(f"AOT preset rejected: {error}", file=sys.stderr)
        return 2
    print("PASS: prepared code preset and identity; lift this exact boot image")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
