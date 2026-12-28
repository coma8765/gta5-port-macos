"""Synthetic owner graph loops. Compare spilled induction with the checked path."""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
import arm_native as arm
import native_graph

BASE = 0x100000


def loop(pc, step, scale, extra, limit=16, fixed=False):
    # while (unsigned(i) < limit) dst[i*scale] = src[i*scale], i += step
    sib = {1: '0a', 4: '8a'}[scale]
    update = '83c0' if step > 0 else '83e8'
    header = '48630424 483d' + limit.to_bytes(4, 'little').hex() + ' 7354'
    source = '488b542408'
    if fixed:
        source = '488d15' + (0x201000 - (pc+12+7)).to_bytes(4, 'little', signed=True).hex()
    sequence = bytes.fromhex(f'{header} {source} 48630c24 0fb604{sib} '
                             f'488b542410 8804{sib} 8b0424 {update}{abs(step):02x} 890424 {extra}')
    return dict(pc=pc, retired=1, hex=(sequence + bytes([0xeb, 254-len(sequence)])).hex())


def generate(path):
    # Both roots can be entered externally. Cases 3 and 4 change a pointer
    # spill or pivot the stack. Neither may receive a grant.
    cases = [(1, 1, ''), (-1, 1, ''), (2, 4, ''), (1, 1, '4889542408'), (1, 1, '4889d4'),
             (1, 1, '', 65537), (1, 1, '', 16, True)]
    rows = [loop(BASE+128*k, *args) for k, args in enumerate(cases)]
    blocks, spans, observed = arm.inventory(rows, len(rows))
    graphs = []
    for row in rows:
        pc = row['pc']
        nodes = [native_graph.Block(addr, len(blocks[addr]), sum(i.size for i, *_ in blocks[addr]),
                                    kind, (1-k,)) for k, (addr, kind) in
                 enumerate(((pc, 'branch'), (pc+12, 'direct')))]
        graphs.append(native_graph.Graph((0, 1), tuple(nodes)))
    text = '\n'.join(arm.emit(blocks, spans, observed, graphs=graphs, arm_runtime=True, offsets={},
                              image_range=(BASE, 4096), data_offsets=True, frame_offsets=True,
                              state_transfer=True, edge_accounting=True))
    assert text.count('loop_enabled = m.direct_memory') == 5
    assert text.count('m.loop_operand(') == 10
    path.write_text(text + '\n')


if __name__ == '__main__':
    generate(Path(sys.argv[1]))
