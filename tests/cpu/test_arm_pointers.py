"""Static pointer proofs over synthetic x86-64 images and import bindings."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from arm_pointers import pointers
from arm_static import discover


BASE = 0x100001000  # Truncation to a 32-bit register loses the high bits.
TARGET, STUB, SLOT = BASE + 96, BASE + 112, BASE + 128
hx = bytes.fromhex


def rip(op, target=TARGET, offset=0):
    prefix = hx(op)
    delta = target - (BASE + offset + len(prefix) + 4)
    return prefix + delta.to_bytes(4, 'little', signed=True)


LEA = rip('48 8d 05')
CALL = hx('ff d0 c3')
WORD = TARGET.to_bytes(8, 'little')


class PointerDiscovery(unittest.TestCase):
    def check(self, code, source=None, *, word=b'', register=None):
        image = (code.ljust(TARGET-BASE, b'\xcc') +
                 hx('31 c0 c3').ljust(STUB-TARGET, b'\xcc') +
                 rip('ff 25', SLOT, STUB-BASE).ljust(SLOT-STUB, b'\xcc') + word)
        # Preserve every existing call, continuation and source unmodified.
        expected = discover(image, BASE, BASE)
        if source:
            expected.append(dict(pc=TARGET, hex='31c0c3', sources=(source,)))
        provider = pointers({SLOT: register} if register else {})
        self.assertEqual(discover(image, BASE, BASE, providers=(provider,)), expected)

    def test_address_requires_use_and_full_width(self):
        self.check(LEA + CALL, 'pointer')
        self.check(LEA + hx('49 89 c2 31 c0 41 ff d2 c3'), 'pointer')  # copy to r10
        self.check(LEA + hx('c3'))
        self.check(hx('c3') + rip('48 8d 05', offset=1) + CALL)
        for target in (BASE-1, BASE+1, SLOT, SLOT+32):
            with self.subTest(target=target):
                self.check(rip('48 8d 05', target) + CALL)

    def test_clobbers_aliases_and_mutation(self):
        for op in ('89 c0', 'b4 00', 'b0 00', '66 31 c0',  # eax, ah, al, ax
                   '48 f7 e1', '48 0f 44 c1', '48 89 0b', 'ff d1'):  # mul, cmov, store, call
            with self.subTest(op=op):
                self.check(LEA + hx(op) + CALL)
        self.check(rip('48 8b 05', SLOT) + rip('48 89 0d', SLOT, 7) + CALL, word=WORD)

    def test_proof_stops_at_joins_and_row_limit(self):
        self.check(hx('74 07') + rip('48 8d 05', offset=2) + CALL)
        self.check(LEA + hx('ff d0 31 c0 eb fa'))  # late edge into the call
        self.check(LEA + b'\x90'*63 + CALL)

    def test_immutable_words_only(self):
        for code in (rip('48 8b 05', SLOT) + CALL, rip('ff 15', SLOT) + hx('c3')):
            with self.subTest(code=code.hex()):
                self.check(code, 'pointer', word=WORD)
                self.check(code)  # slot outside verified RX
                self.check(code, word=WORD[:-1])
                self.check(code, word=WORD, register='rdi')  # import, never raw data
                for value in (0, SLOT+8, 2**64-1):
                    self.check(code, word=value.to_bytes(8, 'little'))
        self.check(rip('64 48 8b 05', SLOT) + CALL, word=WORD)
        self.check(rip('65 ff 15', SLOT) + hx('c3'), word=WORD)

    def test_callback_requires_live_argument_and_exact_thunk(self):
        arg = rip('48 8d 3d')
        self.check(arg + hx('31 ff') + rip('e8', STUB, 9) + hx('c3'), register='rdi')
        self.check(arg + rip('e8', TARGET, 7) + hx('c3'), register='rdi')
        # The callback comes from an immutable word. The PLT slot is separate.
        code = rip('48 8b 3d', SLOT+8) + rip('e8', STUB, 7) + hx('c3')
        self.check(code, 'callback', word=bytes(8)+WORD, register='rdi')

    def test_callback_and_worker_signatures(self):
        direct = rip('e8', STUB, 7) + hx('c3')
        indirect = rip('ff 15', SLOT, 7) + hx('c3')
        for register, op, source in (('rdi', '48 8d 3d', 'callback'),
                                     ('rcx', '48 8d 0d', 'callback'),
                                     ('rdx', '48 8d 15', 'thread')):
            with self.subTest(register=register):
                arg = rip(op)
                self.check(arg + direct, source, register=register)
                self.check(arg + indirect, source, register=register)
                self.check(LEA + direct, register=register)
                self.check(arg + indirect)
                self.check(arg + rip('64 ff 15', SLOT, 7) + hx('c3'), register=register)


if __name__ == '__main__':
    unittest.main()
