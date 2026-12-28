"""Small synthetic paths with alternative targets and graph boundaries."""
import json
from pathlib import Path
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from native_graph import Block, Graph
from native_path_study import study

A, B, C, D = range(10001, 10005)
GRAPH = Graph((0, 2), (Block(A, 1, 4, 'branch', (1, 2)), Block(B, 2, 4, 'call', (3,)),
                       Block(C, 3, 4, 'call', (3,)), Block(D, 4, 4, 'ret', (0,))))


class PathStudy(unittest.TestCase):
    def replay(self, train, trace, **kwargs):
        result = study([GRAPH], train, [trace], **kwargs)
        row = result['replays'][0]
        self.assertEqual(row['chunks'], sum(row[k] for k in (
            'exact_matches', 'prefix_side_exits', 'truncated_prefixes', 'rejected_chunks')))
        return row

    def test_side_exit_blocks_later_chunks_until_new_entry(self):
        row = self.replay([A, B, D], [A, C, D, A, B, D, 0, A, B, D], width=3)
        self.assertEqual((row['entries'], row['exact_matches'], row['prefix_side_exits']), (2, 1, 1))
        self.assertEqual((row['rejected_chunks'], row['blocked_after_exit']), (1, 1))
        self.assertEqual((row['matched_steps'], row['calls'], row['returns']), (8, 1, 1))
        self.assertEqual(row['exact_steps'], 7)

    def test_terminal_and_longer_branch_share_prefix(self):
        train = [A, 0, A, B, D, 0, A, C, D]
        result = study([GRAPH], train, [train, [A, B], [A, C, D]])
        p = result['plan']
        self.assertEqual((p['naive_labels'], p['trie_labels'], p['unique_labels'], p['forks']), (7, 5, 4, 1))
        self.assertEqual((p['naive_duplicates'], p['trie_duplicates']), (3, 1))
        self.assertEqual((p['naive_steps'], p['trie_steps']), (16, 14))
        self.assertEqual(result['train'], result['replays'][0])
        self.assertEqual(result['train']['exact_matches'], 3)
        self.assertEqual(result['replays'][1]['truncated_prefixes'], 1)
        self.assertEqual(result['replays'][2]['matched_steps'], 8)
        self.assertNotIn(str(A), json.dumps(result))

    def test_cold_entry_marker_and_missing_edge(self):
        row = self.replay([A, B, D], [B, D, 0, C, D, A, B, D, 0, A, B, D, A, A, B, D], width=3)
        self.assertEqual((row['entries'], row['chunks'], row['graph_blocks']), (3, 5, 12))
        self.assertEqual((row['matched_blocks'], row['exact_matches']), (7, 2))
        self.assertEqual(row['blocked_after_exit'], 1)

    def test_repeat_and_rank_by_steps(self):
        path = [A, B, D] * 4
        row = self.replay(path, path, width=3)
        self.assertEqual((row['entries'], row['exact_matches'], row['matched_steps']), (1, 4, 28))
        row = self.replay([A, 0, A, 0, C, D], [A, 0, C, D], top_k=1)
        self.assertEqual((row['matched_steps'], row['rejected_chunks']), (7, 1))

    def test_no_restart_from_shorter_terminal(self):
        row = self.replay([A, 0, C, D], [A, C, D, A, C, D], width=3)
        self.assertEqual((row['matched_steps'], row['prefix_side_exits'], row['blocked_after_exit']), (1, 1, 1))

    def test_cli_aggregate_only(self):
        with TemporaryDirectory() as temp:
            folder = Path(temp)
            profile, sites, trace = (folder / p for p in ('blocks.jsonl', 'n0-sites.tsv', 'train'))
            profile.write_text(json.dumps(dict(id=0, pc=A, insns=1, retired=100, hex='eb00')))
            sites.write_text(f'0\t{A}\t1\teb00\n1\t{A+2}\t1\tebfc\n')
            trace.write_bytes(struct.pack('<QQQ', A, A+2, 0)*3)
            tool = Path(__file__).resolve().parents[2] / 'tools' / 'native_path_study.py'
            cmd = [sys.executable, '-B', tool, '--profile', folder, '--warm-sites', sites,
                   '--graph-trace', trace, '--replay', trace, trace]
            out = subprocess.run(cmd, capture_output=True, text=True, check=True)
            result = json.loads(out.stdout)
            self.assertEqual(result['train']['matched_steps'], 6)
            self.assertEqual(result['replays'], [result['train']]*2)
            for private in (str(folder), str(A), 'eb00'):
                self.assertNotIn(private, out.stdout + out.stderr)

    def test_limits(self):
        for opts in ({'width': 33}, {'width': 0}, {'top_k': 0}, {'top_k': 513}):
            with self.assertRaises(ValueError):
                study([GRAPH], [], **opts)


if __name__ == '__main__':
    unittest.main()
