"""Create private function metadata and reduce N0 streams. Use FDE ordinal + 1, zero for unknown."""
from collections import Counter, defaultdict
import csv
import json
from pathlib import Path
import subprocess
import sys

import capstone as cs
from capstone.x86_const import X86_OP_MEM


def prepare(folder):
    decoder = cs.Cs(cs.CS_ARCH_X86, cs.CS_MODE_64)
    decoder.detail = True
    unknown = 0
    with (folder / 'metadata').open('w') as out:
        for line in (folder / 'blocks.jsonl').read_text().splitlines():
            row = json.loads(line)
            raw = bytes.fromhex(row['hex'])
            ops = list(decoder.disasm(raw, row['pc']))
            n = row['insns']
            kind, reads, writes, counts = 0, 0, 0, []
            if n and len(ops) == n and sum(x.size for x in ops) == len(raw):
                kind = 1 if ops[-1].group(cs.CS_GRP_CALL) else 2 if ops[-1].group(cs.CS_GRP_RET) else 0
                for op in ops:
                    for operand in op.operands:
                        if operand.type == X86_OP_MEM and op.mnemonic != 'lea':
                            reads += bool(operand.access & cs.CS_AC_READ)
                            writes += bool(operand.access & cs.CS_AC_WRITE)
                    counts.extend((reads, writes))
            else:
                counts = [0, 0] * n
                unknown += row['retired']
            print(row['id'], row['function']+1, row['pc'], row['pc']+len(raw), n, kind, *counts, file=out)
    print('charges without matching disassembly', unknown)


def reduce(folder, midpoint):
    fields = 'self nested visits calls matched read_operands write_operands cuts allocated_ns nested_ns isolated_ns'.split()
    totals = defaultdict(Counter)
    edges = Counter()
    lost = 0
    for line in (folder / 'stats').read_text().splitlines():
        which, frame, *data = line.split()
        if which == 'L':
            lost += int(data[0])
        elif which == 'C':
            edges[int(data[0]), int(data[1])] += int(data[2])
        else:
            row = dict(zip(fields, (int(float(v)) for v in data[1:]), strict=True))
            row['train' if int(frame) <= midpoint else 'test'] = row['self']
            totals[int(data[0])].update(row)
    order = sorted(totals, key=lambda key: -totals[key]['train'])
    with (folder / 'functions.csv').open('w', newline='') as f:
        w = csv.writer(f)
        w.writerow(['owner', 'train', 'test', *fields])
        for k in order:
            w.writerow([k, totals[k]['train'], totals[k]['test'], *(totals[k][v] for v in fields)])
    with (folder / 'edges.csv').open('w', newline='') as f:
        w = csv.writer(f)
        w.writerow(['caller', 'callee', 'calls'])
        for (a, b), n in edges.most_common():
            w.writerow([a, b, n])
    print('owners', len(order), 'inferred edges', len(edges), 'stack discontinuities', lost,
          'calls', sum(edges.values()), 'matched returns', sum(t['matched'] for t in totals.values()))


if __name__ == '__main__':
    run, folder, exe = map(Path, sys.argv[1:])
    with (folder / 'frames.csv').open() as f:
        frames = [int(row['frame']) for row in csv.DictReader(f)]
    if not frames or any(n != frames[0] + i for i, n in enumerate(frames)):
        raise ValueError("invalid reduced window")
    prepare(folder)
    with (folder / 'stats').open('w') as f:
        subprocess.run([exe.resolve(), run, folder / 'metadata', str(frames[0]), str(frames[-1])], stdout=f, check=True)
    reduce(folder, (frames[0] + frames[-1]) // 2)
