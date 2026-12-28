# SPDX-License-Identifier: GPL-3.0-or-later
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
TOOL = ROOT / 'tools/check_payload_startup.py'
LOOKUP = b'\x3d' + struct.pack('<I', 0xFDD80000)  # cmp eax, the IOMMU's register block
RET = b'\xc3'
START = ('__crt_start', ('__kernel_init', 0xE8))
BASE = 0x4000


def elf(functions):
    """A minimal ELF64 with a .text and a symbol table. functions: [(name, body)]; a body is code,
    (callee, opcode) or a list of callees."""
    functions = [(name, [body] if isinstance(body, tuple) else [(callee, 0xE8) for callee in body] if isinstance(body, list) else body)
                 for name, body in functions]
    sizes = [len(body) if isinstance(body, bytes) else 5 * len(body) + 1 for _, body in functions]
    addresses, at = {}, BASE
    for (name, _), size in zip(functions, sizes):
        addresses[name] = at
        at += size
    text = b''
    for name, body in functions:
        if not isinstance(body, bytes):
            body = b''.join(bytes([opcode]) + struct.pack('<i', addresses[callee] - addresses[name] - 5 * (index + 1))
                            for index, (callee, opcode) in enumerate(body)) + RET
        text += body
    names, symbols = b'\0', bytes(24)
    for (name, _), size in zip(functions, sizes):
        symbols += struct.pack('<IBBHQQ', len(names), 0x12, 0, 1, addresses[name], size)
        names += name.encode() + b'\0'
    text_at, symbols_at = 64, 64 + len(text)
    names_at = symbols_at + len(symbols)
    headers_at = names_at + len(names)
    header = b'\x7fELF\x02\x01\x01' + bytes(9) + struct.pack('<HHIQQQIHHHHHH', 3, 62, 1, BASE, 0, headers_at, 0, 64, 0, 0, 64, 4, 0)
    sections = [bytes(64),
                struct.pack('<IIQQQQIIQQ', 0, 1, 6, BASE, text_at, len(text), 0, 0, 16, 0),
                struct.pack('<IIQQQQIIQQ', 0, 2, 0, 0, symbols_at, len(symbols), 3, 1, 8, 24),
                struct.pack('<IIQQQQIIQQ', 0, 3, 0, 0, names_at, len(names), 0, 0, 1, 0)]
    return header + text + symbols + names + b''.join(sections)


class PayloadStartupTests(unittest.TestCase):
    def check(self, data):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'payload.elf'
            path.write_bytes(data)
            return subprocess.run([sys.executable, str(TOOL), str(path)], capture_output=True, text=True)

    def test_refuses_the_lookup_inside_the_start_up_code(self):
        result = self.check(elf([START, ('__kernel_init', LOOKUP + RET)]))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('__kernel_init() looks for the IOMMU', result.stderr)

    def test_refuses_the_lookup_in_a_function_the_start_up_code_reaches(self):
        for opcode in (0xE8, 0xE9):
            result = self.check(elf([START, ('__kernel_init', ('middle', opcode)), ('middle', ('find_softc', opcode)),
                                     ('find_softc', LOOKUP + RET)]))
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('find_softc() looks for the IOMMU', result.stderr)

    def test_refuses_the_lookup_in_another_start_up_function(self):
        result = self.check(elf([('__crt_start', ['__kernel_init', '__patch_init', 'main']), ('__kernel_init', RET),
                                 ('__patch_init', LOOKUP + RET), ('main', RET)]))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('__patch_init() looks for the IOMMU', result.stderr)

    def test_leaves_out_main(self):
        result = self.check(elf([('__crt_start', ['__kernel_init', 'main']), ('__kernel_init', RET), ('main', LOOKUP + RET)]))
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_accepts_the_lookup_on_first_use(self):
        result = self.check(elf([START, ('__kernel_init', ('other', 0xE8)), ('other', RET), ('kernel_get_iommu_softc', LOOKUP + RET),
                                 ('kernel_iommu_copyin', ('kernel_get_iommu_softc', 0xE8))]))
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_refuses_what_it_cannot_check(self):
        self.assertNotEqual(self.check(elf([('main', RET)])).returncode, 0)
        self.assertNotEqual(self.check(elf([('__crt_start', RET), ('__kernel_init', RET)])).returncode, 0)
        self.assertNotEqual(self.check(b'not an ELF' * 20).returncode, 0)


if __name__ == '__main__':
    unittest.main()
