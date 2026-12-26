"""Generate and execute synthetic native integer code with the checked Machine."""
from pathlib import Path
import os
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / 'tools'))
import fex_regions_aot as aot
import native_integer


def decode(hex_bytes):
    raw = bytes.fromhex(hex_bytes)
    insn = next(aot.decoder.disasm(raw, 0x100000))
    assert insn.size == len(raw)
    return insn


class NativeInteger(unittest.TestCase):
    def test_keep_original_lowering(self):
        for code in ('89d1', '48c7c0feffffff', 'e809000000', '7402', 'c3'):
            insn = decode(code)
            self.assertEqual(native_integer.lower(insn), aot.lower(insn))

    def test_refuse_unsupported(self):
        # Locked memory RMW, segment base, high byte, segmented indirect, 128-bit vector,
        # RIP-relative two-operand IMUL (different reference RIP base).
        for code in ('f066010f', 'ff07', '48d327', '640fb707', '0f94c4', '64ff10',
                     '0f28c1', '480faf0500000000', '670fb707', 'f0ff07'):
            with self.subTest(code=code), self.assertRaises(aot.Unsupported):
                native_integer.lower(decode(code))

    def test_refuse_bit_operations(self):
        # Uncorrected BEXTR, bit strings, LOCK, segment/addr-size override.
        for code in ('c4e2e8f7c7', 'c4e268f707', 'c4e268f7442701', '0fa307',
                     'c4e37bf00504000000ff', '0fba2701', 'f00fab07', '64c4e269f707', '67c4e269f707'):
            with self.subTest(code=code), self.assertRaises(aot.Unsupported):
                native_integer.lower(decode(code))

    def test_indirect_targets(self):
        for code in ('ffd0', 'ff10', 'ff20', 'ff25f0ffffff'):
            with self.subTest(code=code):
                insn = decode(code)
                body, edges, cc = native_integer.lower(insn)
                self.assertEqual(edges, [])
                self.assertIsNone(cc)
                self.assertTrue(any('memory.text(target)' in line for line in body))
                with self.assertRaises(aot.Unsupported):
                    aot.lower(insn)

    def test_generated_instructions(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            bodies = []
            for code in ('486bc1ff', '0faf07', '668907', '668b07', '480fbf07',
                         '0fb707', '6683f8ff', 'ffc0', '48ffc8', '0f9507',
                         '0f4407', '48c1e002', 'd3e0', '99', 'f7f9', '48f7f9'):
                insn = decode(code)
                lines, targets, cc = native_integer.lower(insn)
                self.assertEqual(targets, [insn.address + insn.size])
                self.assertIsNone(cc)
                bodies.append(f'void op_{code}(Machine& m) {{\n' + '\n'.join(lines) +
                              f'\nm.retire({targets[0]});\n}}')
            # A synthetic table keeps the production header self-contained.
            (folder / 'fixture.hpp').write_text('\n'.join(bodies) + '''
static constexpr Region regions[] = {{{}, op_486bc1ff}};
static constexpr Entry entries[] = {{0x100000, 0}};
''')
            (folder / 'test.cpp').write_text(CPP)
            binary = folder / 'integer'
            env = os.environ.copy()
            if sys.platform == 'darwin' and not env.get('SDKROOT'):
                env['SDKROOT'] = subprocess.check_output(
                    ['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip()
            subprocess.run([env.get('CXX', 'c++'), '-std=c++20', '-O2',
                            '-I', REPO / 'include', '-I', REPO / 'src/cpu', '-I', folder,
                            '-DPS5_FEX_STATIC_HEADER="fixture.hpp"', folder / 'test.cpp',
                            REPO / 'src/cpu/fex_memory.cpp', '-o', binary], check=True, env=env)
            subprocess.run([binary], check=True)


CPP = r'''
#include "fex_static_regions.hpp"
#include <cassert>
using namespace ps5::cpu;
using namespace ps5::cpu::aot;
int main() {
    FexMemory memory;
    auto* bytes = memory.map(0x2000, 4096, 6);
    uint64_t r[16]{};
    Machine m{memory, r, 0x100000, 32, 0, 0, 0, nullptr, nullptr};
    r[7] = 0x2001;
    r[1] = 1ULL << 63;
    op_486bc1ff(m);
    assert(r[0] == r[1] && m.flags == 0x885);
    bytes[1] = 3;
    r[0] = ~0ULL;
    op_0faf07(m);
    assert(r[0] == 0xfffffffd && m.flags == 0x80);

    r[0] = 0x723400008000ULL;
    op_668907(m);
    assert(bytes[0] == 0 && bytes[1] == 0 && bytes[2] == 0x80 && bytes[3] == 0);
    r[0] = ~0ULL;
    op_668b07(m);
    assert(r[0] == 0xffffffffffff8000ULL);
    op_480fbf07(m);
    assert(r[0] == 0xffffffffffff8000ULL);
    op_0fb707(m);
    assert(r[0] == 0x8000);
    op_6683f8ff(m);
    assert(m.flags == 0x91);
    r[0] = ~0ULL;
    op_ffc0(m);
    assert(r[0] == 0 && m.flags == 0x55);
    op_48ffc8(m);
    assert(r[0] == ~0ULL && m.flags == 0x95);
    op_0f9507(m);
    assert(bytes[1] == 1 && bytes[2] == 0x80);
    op_0f4407(m);
    assert(r[0] == 0xffffffff && m.flags == 0x95);
    m.flags = 0x40;
    op_0f4407(m);
    assert(r[0] == 0x8001 && m.flags == 0x40);
    r[0] = 1ULL << 62;
    op_48c1e002(m);
    assert(r[0] == 0 && m.flags == 0x845);
    r[0] = ~0ULL;
    r[1] = 32;
    op_d3e0(m);
    assert(r[0] == 0xffffffff && m.flags == 0x845);
    r[0] = -7ULL;
    r[1] = 3;
    op_99(m);
    assert(r[2] == 0xffffffff);
    op_f7f9(m);
    assert(r[0] == 0xfffffffe && r[2] == 0xffffffff && m.flags == 0x845);
    r[0] = -7ULL;
    r[2] = ~0ULL;
    op_48f7f9(m);
    assert(r[0] == -2ULL && r[2] == ~0ULL && m.flags == 0x845);
    assert(m.left == 15);

    // Invalid divisor, overflowing quotient, and a memory fault (even on
    // false CMOV) must leave the faulting instruction completely unretired.
    auto refuse = [&](auto operation) {
        const auto before = std::to_array(r);
        const auto pc = m.pc;
        operation(m);
        assert(before == std::to_array(r) && pc == m.pc && m.left == 15 && m.flags == 0x845);
    };
    r[1] = 0;
    refuse(op_f7f9);
    r[1] = ~0ULL;
    r[0] = 1ULL << 63;
    refuse(op_48f7f9);
    r[0] = 0x80000000;
    refuse(op_f7f9);
    r[7] = 0x3000;
    refuse(op_0faf07);
    refuse(op_668907);
    refuse(op_0fb707);
    m.flags = 0x805;
    op_0f4407(m);
    assert(m.left == 15 && r[0] == 0x80000000 && m.flags == 0x805);
}
'''

if __name__ == '__main__':
    unittest.main()
