#!/usr/bin/env python3
"""Convert a binary asset into a C header with array + size."""
import pathlib
import sys


def main() -> int:
    if len(sys.argv) != 4:
        print(f"usage: {sys.argv[0]} <input> <output.h> <symbol>", file=sys.stderr)
        return 2
    src = pathlib.Path(sys.argv[1])
    dst = pathlib.Path(sys.argv[2])
    sym = sys.argv[3]
    data = src.read_bytes()
    dst.parent.mkdir(parents=True, exist_ok=True)
    lines = [
        "#pragma once",
        "#include <stddef.h>",
        f"static const unsigned char {sym}[] = {{",
    ]
    for i in range(0, len(data), 16):
        chunk = ", ".join(f"0x{b:02x}" for b in data[i : i + 16])
        lines.append(f"    {chunk},")
    lines.append("};")
    lines.append(f"static const size_t {sym}_size = {len(data)}u;")
    dst.write_text("\n".join(lines) + "\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
