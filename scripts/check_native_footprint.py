#!/usr/bin/env python3
"""Verify bundled native-install exefs.nsp RAM footprint fits kNativeFootprintBytes."""

import pathlib
import re
import struct
import sys


def align_page_4k(size: int) -> int:
    return (size + 0xFFF) & ~0xFFF


def parse_limit_from_header(header_path: pathlib.Path) -> int:
    text = header_path.read_text(encoding="utf-8")
    match = re.search(
        r"kNativeFootprintBytes\s*=\s*(\d+)(?:ULL|UL|U|LL|L)?\s*<<\s*(\d+)\s*;",
        text,
    )
    if match:
        return int(match.group(1)) << int(match.group(2))
    match_plain = re.search(
        r"kNativeFootprintBytes\s*=\s*(0x[0-9a-fA-F]+|\d+)(?:ULL|UL|U|LL|L)?\s*;",
        text,
    )
    if match_plain:
        return int(match_plain.group(1), 0)
    raise RuntimeError(f"Could not parse kNativeFootprintBytes from {header_path}")


def parse_exefs_ram_footprint(exefs_path: pathlib.Path) -> tuple[int, list[str]]:
    data = exefs_path.read_bytes()
    if len(data) < 16 or data[:4] != b"PFS0":
        raise RuntimeError(f"{exefs_path}: not a valid PFS0 archive")

    file_count, str_table_size, _ = struct.unpack_from("<III", data, 4)
    if file_count == 0 or file_count > 64 or str_table_size > 65536:
        raise RuntimeError(f"{exefs_path}: invalid PFS0 table header")

    entries_bytes = file_count * 24
    data_base = 16 + entries_bytes + str_table_size
    if len(data) < data_base:
        raise RuntimeError(f"{exefs_path}: truncated PFS0 header")

    total_ram = 0
    found_main = False
    found_stack = False
    details: list[str] = []

    for i in range(file_count):
        file_off, file_sz, name_off, _ = struct.unpack_from("<QQII", data, 16 + i * 24)
        if name_off >= str_table_size:
            continue
        raw_name = data[16 + entries_bytes + name_off : data_base]
        name = raw_name.split(b"\x00", 1)[0].decode("ascii", errors="replace")
        abs_off = data_base + file_off

        if name == "main.npdm" and file_sz >= 0x20:
            if abs_off + 0x20 > len(data) or data[abs_off : abs_off + 4] != b"META":
                raise RuntimeError(f"{exefs_path}: invalid main.npdm")
            stack_sz = struct.unpack_from("<I", data, abs_off + 0x1C)[0]
            stack_ram = align_page_4k(stack_sz)
            total_ram += stack_ram
            found_stack = stack_sz != 0
            details.append(f"main.npdm stack=0x{stack_sz:x} (aligned {stack_ram})")
        elif file_sz >= 0x40 and abs_off + 0x40 <= len(data):
            if data[abs_off : abs_off + 4] == b"NSO0":
                text_sz = struct.unpack_from("<I", data, abs_off + 0x18)[0]
                ro_sz = struct.unpack_from("<I", data, abs_off + 0x28)[0]
                data_sz = struct.unpack_from("<I", data, abs_off + 0x38)[0]
                bss_sz = struct.unpack_from("<I", data, abs_off + 0x3C)[0]
                nso_ram = (
                    align_page_4k(text_sz)
                    + align_page_4k(ro_sz)
                    + align_page_4k(data_sz + bss_sz)
                )
                total_ram += nso_ram
                if name == "main" and text_sz:
                    found_main = True
                details.append(
                    f"{name} text=0x{text_sz:x} ro=0x{ro_sz:x} "
                    f"data=0x{data_sz:x} bss=0x{bss_sz:x} (aligned {nso_ram})"
                )

    if not found_main or not found_stack or total_ram == 0:
        raise RuntimeError(
            f"{exefs_path}: incomplete exefs (found_main={found_main}, found_stack={found_stack})"
        )
    return total_ram, details


def main() -> int:
    if len(sys.argv) != 3:
        print(
            "usage: check_native_footprint.py <exefs.nsp> <src/app/native_memory.hpp>",
            file=sys.stderr,
        )
        return 2

    exefs_path = pathlib.Path(sys.argv[1])
    header_path = pathlib.Path(sys.argv[2])
    limit = parse_limit_from_header(header_path)
    footprint, details = parse_exefs_ram_footprint(exefs_path)

    for line in details:
        print(f"[native-footprint] {line}")

    headroom = limit - footprint
    if footprint > limit:
        print(
            f"[native-footprint] ERROR: {exefs_path} RAM footprint {footprint} bytes "
            f"({footprint / 1048576:.4f} MiB) exceeds kNativeFootprintBytes={limit} bytes "
            f"({limit / 1048576:.2f} MiB) by {-headroom} bytes.",
            file=sys.stderr,
        )
        return 1

    print(
        f"[native-footprint] OK: {footprint} bytes ({footprint / 1048576:.4f} MiB) "
        f"<= {limit} bytes ({limit / 1048576:.2f} MiB), headroom={headroom} bytes "
        f"({headroom / 1024:.1f} KiB)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
