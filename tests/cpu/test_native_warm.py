"""Synthetic N0 inventory qualification for private ARM startup hints."""
from pathlib import Path
import json
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from native_warm import hints


class WarmSites(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.path = Path(tmp.name) / 'n0-sites.tsv'
        self.rows = [dict(id=1, pc=5100, insns=1, hex='90')]
        self.source = '0\t5000\t1\t90\n1\t5100\t1\t90\n'

    def test_order_and_exclusions(self):
        self.path.write_text(self.source + '2\t5200\t1\t90\n3\t5000\t1\t90\n'
                             '4\t5400\t1\tcc\n5\t5500\t0\t\n6\t5100\t2\t9090\n')
        self.assertEqual(hints(self.path, self.rows), [5000, 5200])

    def test_keep_tail_of_first_appearances(self):
        self.path.write_text(self.source + ''.join(f'{i}\t{6000+i}\t1\t90\n' for i in range(2, 4098))
                             + '4098\t5000\t1\t90\n')
        self.assertEqual(hints(self.path, self.rows), list(range(6002, 10098)))

    def test_cli(self):
        directory = self.path.parent
        self.path.write_text(self.source)
        (directory / 'blocks.jsonl').write_text(json.dumps(dict(self.rows[0], retired=1)) + '\n')
        cold, ordinary = directory / 'cold', directory / 'ordinary'
        cmd = [sys.executable, '-B', str(Path(__file__).resolve().parents[2] / 'tools/arm_native.py'),
               '--profile', str(directory), '--output']
        subprocess.run([*cmd, cold, '--warm-sites', self.path], check=True)
        subprocess.run([*cmd, ordinary], check=True)
        data = cold.read_text()
        self.assertTrue(data.endswith(ordinary.read_text()))
        self.assertEqual(data.split('// Generated private')[0].splitlines(),
                         ['#define PS5_ARM_WARM_SITES 1', 'static constexpr uint64_t warm_sites[] = {',
                          '  0x1388ULL,', '};'])

    def test_mismatched_inventory(self):
        for data in (self.source.splitlines(True)[0], self.source.replace('5100', '5200'),
                     self.source.replace('90', '91'), self.source.replace('5100\t1', '5100\t2'),
                     self.source + '3\t5200\t1\t90\n', self.source + '2\t0\t1\t90\n',
                     self.source + '2\t5200\t256\t90\n', self.source + '2\t5200\t1\t9\n',
                     self.source + f'2\t{(1<<47)-1}\t2\t9090\n', self.source[:-1]):
            with self.subTest(data=data), self.assertRaises(ValueError):
                self.path.write_text(data)
                hints(self.path, self.rows)


if __name__ == '__main__':
    unittest.main()
