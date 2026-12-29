"""Offline N0 instruction coverage adapter tests."""
from importlib.util import find_spec
from pathlib import Path
import json
import struct
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
if __name__ == '__main__' and not (find_spec('numpy') and find_spec('capstone')):
    sys.exit(77)
from static_coverage import static_inventory
from static_coverage_n0 import observations


DIGEST = 'ab' * 32


class N0Test(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        run = self.run_dir = Path(tmp.name)
        (run / 'inputs.json').write_text(json.dumps(dict(load=2, skip=1, frames=2, image=DIGEST)))
        (run / 'frames.csv').write_text('sequence,block_exits,calls,fex_ns,native\n'
                                        '3,1,1,1,2\n4,5,4,4,5\n')
        (run / 'n0-sites.tsv').write_text('0\t100\t2\t6690c3\n1\t102\t1\tc3\n2\t200\t1\t90\n')
        (run / 'n0-3.bin').write_bytes(struct.pack('<I', 256+2))
        (run / 'n0-3.ns').write_bytes(struct.pack('<Q', 1))
        (run / 'n0-4.bin').write_bytes(struct.pack('<5I', 256+2, 512+1, 256+1, 256, 1024+256+1))
        (run / 'n0-4.ns').write_bytes(struct.pack('<4Q', 1, 1, 1, 1))
        self.data = bytes.fromhex('6690c3')

    def test_partial_zero_overlapping_and_external(self):
        self.assertEqual(observations(self.run_dir, self.data, 100, 4, 4, DIGEST),
                         [[100, 2], [102, 2], [200, 1]])
        self.assertEqual(observations(self.run_dir, self.data, 100, 3, 4, DIGEST),
                         [[100, 3], [102, 3], [200, 1]])

    def test_omitted_page_crossing_instruction(self):
        (self.run_dir / 'n0-sites.tsv').write_text('0\t4094\t2\t90\n1\t102\t1\tc3\n2\t200\t1\t90\n')
        self.assertEqual(observations(self.run_dir, bytes.fromhex('906690'), 4094, 3, 3, DIGEST),
                         [[4094, 1], [4095, 1]])
        with self.assertRaises(ValueError):
            observations(self.run_dir, bytes.fromhex('9090'), 4094, 3, 3, DIGEST)

    def test_static_header_independent_of_profile(self):
        from native_owner import BASE, LOOP
        folder = self.run_dir
        image = folder / 'rx'
        image.write_bytes(LOOP)
        tool = Path(__file__).resolve().parents[2] / 'tools' / 'arm_native.py'

        def generate(name):
            output = folder / name
            subprocess.run([sys.executable, '-B', tool, '--static', image, '--base', str(BASE),
                            '--entry', str(BASE), '--output', output], cwd=folder,
                           check=True, stdout=subprocess.PIPE)
            return output

        header = generate('first.hpp')
        (folder / 'profile').mkdir()
        (folder / 'profile/blocks.jsonl').write_text('invalid profile')
        self.assertEqual(header.read_bytes(), generate('second.hpp').read_bytes())
        sites = static_inventory(header, LOOP, BASE)
        self.assertEqual(sites['discovered'], [BASE + i for i in (0, 2, 5, 8, 10)])
        self.assertEqual(sites['lowered'], sites['discovered'][:-1])
        self.assertEqual(sites['emitted'], sites['lowered'])
        self.assertEqual(sites['public_entries'], [pc for pc, _ in sites['block_lengths']])
        self.assertIn(BASE, sites['public_entries'])
        with self.assertRaises(ValueError):
            static_inventory(header, bytes(len(LOOP)), BASE)

    def test_ordinary_and_resumed_guards(self):
        from arm_native import emit, inventory
        from native_owner import BASE, LOOP
        blocks, spans, _ = inventory([dict(pc=BASE, hex=LOOP.hex(), retired=1)], 1)
        header = self.run_dir / 'guards.hpp'
        for observed in (set(), {BASE + 2}):
            lines = emit(blocks, spans, observed, offsets={}, data_offsets=True,
                         arm_runtime=True, image=(BASE, LOOP))
            header.write_text('\n'.join(lines) + '\n')
            result = static_inventory(header, LOOP, BASE)
            expected = {pc: 1 for pc in result['emitted']} if observed else {BASE: 4}
            self.assertEqual(dict(result['block_lengths']), expected)
        # An interior must name its own containing block.
        header.write_text(header.read_text().replace(f', r{BASE}}},', f', r{BASE+2}}},'))
        with self.assertRaises(ValueError):
            static_inventory(header, LOOP, BASE)

    def test_bad_input(self):
        with self.assertRaises(ValueError):
            observations(self.run_dir, self.data, 100, 3, 4, 'cd' * 32)
        with self.assertRaises(ValueError):
            observations(self.run_dir, self.data, 100, 2, 4, DIGEST)
        with self.assertRaises(ValueError):
            observations(self.run_dir, bytes(3), 100, 4, 4, DIGEST)
        (self.run_dir / 'n0-3.bin').write_bytes(struct.pack('<I', 256+3))
        with self.assertRaises(ValueError):
            observations(self.run_dir, self.data, 100, 4, 4, DIGEST)


if __name__ == '__main__':
    unittest.main()
