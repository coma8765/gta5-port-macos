"""Static pointer proofs over synthetic x86-64 images and import bindings."""
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from arm_pointers import Callback, pointers
from arm_prebuild import static_providers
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
    def image(self, code, word=b''):
        return (code.ljust(TARGET-BASE, b'\xcc') +
                hx('31 c0 c3').ljust(STUB-TARGET, b'\xcc') +
                rip('ff 25', SLOT, STUB-BASE).ljust(SLOT-STUB, b'\xcc') + word)

    def check(self, code, source=None, *, word=b'', register=None, facts=()):
        image = self.image(code, word)
        # Preserve every existing call, continuation and source unmodified.
        expected = discover(image, BASE, BASE)
        if source:
            expected.append(dict(pc=TARGET, hex='31c0c3', sources=(source,)))
            if facts:
                expected[-1]['callbacks'] = facts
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

    def test_typed_calls_and_thunks(self):
        for kind, op in (('qsort', '48 8d 0d'), ('bsearch', '4c 8d 05'),
                         ('atexit', '48 8d 3d'), ('cxa_atexit', '48 8d 3d'),
                         ('thread_create', '48 8d 15'), ('posix_thread_create', '48 8d 15')):
            with self.subTest(kind=kind):
                source = 'thread' if kind.endswith('thread_create') else 'callback'
                for call in (rip('e8', STUB, 7), rip('ff 15', SLOT, 7)):
                    self.check(rip(op) + call + hx('c3'), source, register=kind,
                               facts=(Callback(kind, TARGET-BASE, 7),))
                    self.check(LEA + call + hx('c3'), register=kind)

    def test_shared_target_preserves_signatures_and_sites(self):
        slots = {SLOT: 'qsort', SLOT+8: 'bsearch'}
        code = b''
        for slot, op in ((SLOT, '48 8d 0d'), (SLOT+8, '4c 8d 05'), (SLOT, '48 8d 0d')):
            code += rip(op, offset=len(code))
            code += rip('ff 15', slot, len(code))
        image = self.image(code + hx('c3'))
        expected = discover(image, BASE, BASE)
        expected.append(dict(pc=TARGET, hex='31c0c3', sources=('callback',), callbacks=(
            Callback('bsearch', TARGET-BASE, 20), Callback('qsort', TARGET-BASE, 7),
            Callback('qsort', TARGET-BASE, 33))))
        provider = pointers(slots)
        for delta in (0, 0, 4096):
            relocated = pointers({k+delta: v for k, v in slots.items()}) if delta else provider
            rows = discover(image, BASE+delta, BASE+delta, providers=(relocated,))
            self.assertEqual(rows, [dict(r, pc=r['pc']+delta) for r in expected])

    def test_comparison_clobbers_and_joins(self):
        for kind, op, writes in (('bsearch', '4c 8d 05', ('41 b0 00', '66 45 31 c0', '45 31 c0')),
                                 ('qsort', '48 8d 0d', ('b5 00', '66 31 c9', '31 c9'))):
            with self.subTest(kind=kind):
                for write in (*writes, '48 f7 e1', '48 89 03', 'ff d0'):
                    body = rip(op) + hx(write)
                    self.check(body + rip('ff 15', SLOT, len(body)) + hx('c3'), register=kind)
                # Both predecessors set the argument, to different targets.
                body = hx('74 09') + rip(op, offset=2) + hx('eb 07') + rip(op, STUB, 11)
                self.check(body + rip('ff 15', SLOT, len(body)) + hx('c3'), register=kind)
                for target in (BASE-1, BASE+1, SLOT, SLOT+8):
                    self.check(rip(op, target) + rip('ff 15', SLOT, 7) + hx('c3'), register=kind)
        call = rip('ff 15', SLOT, 7) + hx('c3')
        self.check(rip('4c 8b 05', SLOT) + call, word=WORD, register='bsearch')
        self.check(rip('4c 8b 05', SLOT+1) + call, word=b'\0'+WORD, register='bsearch')
        self.check(rip('4c 8b 05', SLOT+8) + call, register='bsearch')
        self.check(rip('4c 8b 05', SLOT+8) + call, 'callback', word=bytes(8)+WORD,
                   register='bsearch', facts=(Callback('bsearch', TARGET-BASE, 7),))

    def test_no_proof_from_intermediate_round(self):
        image = self.image(rip('4c 8d 05') + rip('ff 15', SLOT, 7) + hx('c3'))
        provider = pointers({SLOT: 'bsearch'})
        # A separate provider finds a second entry at the call itself.
        for rows in (discover(image, BASE, BASE, providers=(provider, lambda *_: [(7, 'late')])),
                     discover(image, BASE, BASE, providers=(provider,), limit=4)):
            self.assertFalse(any('callbacks' in r for r in rows))

    def test_callback_artifacts(self):
        with tempfile.TemporaryDirectory() as folder:
            path, tables = Path(folder)/'callbacks', Path(folder)/'tables'
            tables.touch()
            image = self.image(rip('48 8d 0d') + rip('ff 15', SLOT, 7) + hx('c3'))
            path.write_text(f'{SLOT} rcx\n')
            rows = discover(image, BASE, BASE, providers=static_providers(path, tables, ()))
            self.assertEqual(rows[-1], dict(pc=TARGET, hex='31c0c3', sources=('callback',)))
            for row in ('r8', 'unknown', 'bsearch extra', f'qsort\n{SLOT} bsearch'):
                path.write_text(f'{SLOT} {row}\n')
                with self.assertRaises(ValueError):
                    static_providers(path, tables, ())


if __name__ == '__main__':
    unittest.main()
