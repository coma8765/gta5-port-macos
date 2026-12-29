"""Generate CLD / repeated string / UD2 fixtures with separate restart PCs."""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from arm_native import emit, fuse, inventory
from native_graph import select_static


def generate(header, image):
    forms = ('f3aa', 'f3ab', 'f348ab', 'f3a6', 'f348a7', 'f348a5')
    rows = [dict(pc=0x100000 + 8*j, hex='fc'+form+'0f0b', retired=1)
            for j, form in enumerate(forms)]
    blocks, spans, observed = inventory(rows, len(rows))
    entries = []
    for row in rows:
        pc = row['pc'] + 1
        (i, _, edges, _), = blocks[pc]
        if edges or fuse(blocks[pc], data_singles=True):
            raise ValueError('REP needs an independent step without an unconditional RAM grant')
        raw = ','.join(map(str, bytes.fromhex(row['hex'])))
        entries.append(f'{{"{i.mnemonic}", {pc}, {i.size}, {i.operands[0].size}, {{{raw}}}}},')
    graphs = select_static(blocks, spans, {}, rows[0]['pc'])
    body = emit(blocks, spans, observed, graphs=graphs, offsets={}, state_transfer=True)
    header.write_text('\n'.join(body) + '\n')
    image.write_text('\n'.join(entries) + '\n')


if __name__ == '__main__':
    generate(Path(sys.argv[1]), Path(sys.argv[2]))
