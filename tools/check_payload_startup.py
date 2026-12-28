#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Refuse a payload whose start-up looks for the IOMMU before main().

ps5-payload-sdk v0.43 and later find the IOMMU driver's kernel address by reading kernel data 8 bytes at a time, with five
system calls per read. In __kernel_init() that runs before main(), for every payload. Playden gives the root helper 5 seconds
to answer, and the lookup alone can take longer (#1574). None of Playden's payloads writes through the IOMMU, so the SDK in
dependencies.lock.json is built with scripts/payload-sdk/crt-lazy-iommu.patch, and this check fails when an SDK update drops it.

It follows the direct calls from the entry point, __crt_start(), and leaves out main(). It reads bytes, not instructions, so it
is a guard for the code clang makes from this SDK, not a proof for any ELF.

Usage: check_payload_startup.py PAYLOAD.elf...
"""
import struct
import sys

# The register block address the lookup compares with; no other start-up code uses it.
IOMMU_MMIO = struct.pack("<I", 0xFDD80000)
SHT_SYMTAB, STT_FUNC = 2, 2


def functions(data):
    """Name -> (address, code) for every function in the ELF's symbol table."""
    if data[:6] != b"\x7fELF\x02\x01":
        raise ValueError("not a 64-bit little-endian ELF")
    offset, = struct.unpack_from("<Q", data, 0x28)
    size, count = struct.unpack_from("<HH", data, 0x3A)
    sections = [struct.unpack_from("<IIQQQQIIQQ", data, offset + size * index) for index in range(count)]
    found = {}
    for _, kind, _, _, start, length, link, _, _, entry in sections:
        if kind != SHT_SYMTAB:
            continue
        names = sections[link][4]
        for at in range(start, start + length, entry):
            name, info, _, section, value, extent = struct.unpack_from("<IBBHQQ", data, at)
            if info & 15 != STT_FUNC or not extent or not 0 < section < count:
                continue
            _, _, _, base, file_offset, *_ = sections[section]
            code = file_offset + value - base
            text = data[names + name:data.index(b"\0", names + name)].decode()
            found[text] = (value, data[code:code + extent])
    return found


def lookup_at_start(data):
    """The function that looks for the IOMMU during start-up, or None."""
    found = functions(data)
    if "__crt_start" not in found:
        raise ValueError("no __crt_start symbol: can't check the start-up code")
    by_address = {address: name for name, (address, _) in found.items()}
    pending, seen = ["__crt_start"], {"main"}
    while pending:
        name = pending.pop()
        if name in seen:
            continue
        seen.add(name)
        address, code = found[name]
        if IOMMU_MMIO in code:
            return name
        for at in range(len(code) - 4):
            if code[at] in (0xE8, 0xE9):  # call or tail jump, 32-bit relative
                target = address + at + 5 + struct.unpack_from("<i", code, at + 1)[0]
                if target in by_address:
                    pending.append(by_address[target])
    if "__kernel_init" not in seen:
        raise ValueError("the start-up code doesn't call __kernel_init: can't check it")
    return None


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    for path in sys.argv[1:]:
        with open(path, "rb") as file:
            try:
                name = lookup_at_start(file.read())
            except ValueError as error:
                sys.exit(f"{path}: {error}")
        if name:
            sys.exit(f"{path}: {name}() looks for the IOMMU before main(), which can take longer than Playden waits (#1574). "
                     "Use an SDK with scripts/payload-sdk/crt-lazy-iommu.patch.")


if __name__ == "__main__":
    main()
