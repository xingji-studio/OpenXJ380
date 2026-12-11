#!/usr/bin/env python3
"""Extract only the BSD Intel register definitions used by the 8260 transport.

Input is a local, hash-checked OpenBSD source file. This tool never downloads
code. Only used wire constants and register-address arithmetic helpers are kept.
"""
import argparse
import hashlib
from pathlib import Path
import re


ROOT = Path(__file__).resolve().parents[1]
SOURCE_SHA256 = "0c6cc83d43df01292fca2768f82cb821a640a66c444a5044a3b9c78ffd0c09e7"


def extract(source: Path) -> bytes:
    original = source.read_bytes()
    if hashlib.sha256(original).hexdigest() != SOURCE_SHA256:
        raise ValueError("input does not match the pinned OpenBSD if_iwmreg.h")
    text = original.decode()
    definitions = {}
    lines = iter(text.splitlines(keepends=True))
    for line in lines:
        match = re.match(r"#define\s+(IWM_\w+)", line)
        if not match:
            continue
        definition = line
        while definition.rstrip().endswith("\\"):
            definition += next(lines)
        definitions[match[1]] = definition
    for name in ("IWM_FH_MEM_CBBC_QUEUE", "IWM_SCD_QUEUE_RDPTR", "IWM_SCD_QUEUE_STATUS_BITS"):
        start = text.index("static inline unsigned int " + name + "(")
        end = text.index("\n}", start) + 2
        definitions[name] = text[start:end] + "\n"
    used = set()
    for path in sorted((ROOT / "kmod/wifi").glob("*.cpp")):
        used.update(re.findall(r"\bIWM_\w+\b", path.read_text()))
    pending = list(used)
    while pending:
        name = pending.pop()
        if name not in definitions:
            raise ValueError(f"missing register definition: {name}")
        dependencies = set(re.findall(r"\bIWM_\w+\b", definitions[name]))
        for dependency in dependencies - used:
            used.add(dependency)
            pending.append(dependency)
    preamble = text[:text.index("/*\n * CSR (control and status registers)")]
    result = preamble + "#pragma once\n\n/* Extracted by tools/sync_wifi_registers.py; BSD alternative selected. */\n"
    result += "".join(definition for name, definition in definitions.items() if name in used)
    return result.encode()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()
    output = ROOT / "kmod/wifi/upstream/iwm-registers.h"
    try:
        data = extract(args.source)
        if args.check:
            if not output.exists() or output.read_bytes() != data:
                raise ValueError("extracted register definitions are stale")
        else:
            output.write_bytes(data)
    except (ValueError, OSError) as error:
        parser.exit(1, f"wifi register extraction: {error}\n")


if __name__ == "__main__":
    main()
