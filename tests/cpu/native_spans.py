"""Generate synthetic fused blocks and an interior entry for Dispatcher tests."""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from arm_native import emit, fuse, inventory

CASES = (
    '90 894500 8b4d00 894d04 8b5504',  # NOP, store, load, store, load
    '50 51 5a 5b',                     # PUSH RAX, RCX, POP RDX, RBX
    '894500 89fd 8b4d00',              # MOV EBP, EDI invalidates the base
    '8b4500 8b4d04',                   # read-only pair
    '894500 c5f8284504',               # store then possibly misaligned VMOVAPS
    '894500 895700 8b4d00 8b5f00',     # interleaved, bases may alias
    '894500 ff7500 8b4d00',            # dual-memory PUSH [RBP] stays checked
    'c5fe7f4500 c5fe6f4d00',           # split 32-byte vector banks
    '48890424 488b4d00',               # independent spill and reload through RSP/RBP
    '488b4500 48890424',               # checked read before a separate write
)


def generate(path):
    rows = []
    image = bytearray()
    for j, text in enumerate(CASES):
        code = bytes.fromhex(text)
        pc = 0x100000 + j * 32
        image += code.ljust(32, b'\xcc')
        rows.append(dict(pc=pc, retired=1, hex=code.hex()))
    # Enter at the first load, skipping the NOP and the initial store.
    rows.append(dict(pc=0x100004, retired=1, hex=image[4:13].hex()))
    blocks, spans, observed = inventory(rows, len(rows))
    assert len(blocks) == len(CASES)
    grouped = [[len(g['uses']) for g in fuse(seq)] for seq in blocks.values()]
    assert grouped == [[4], [4], [], [2], [2], [2, 2], [2], [2], [], []], grouped
    for j in (8, 9):
        seq = blocks[0x100000 + j * 32]
        assert len(fuse(seq, stack_singles=True)) == 2
    path.write_text('\n'.join(emit(blocks, spans, observed)) + '\n')
    path.with_suffix('.inc').write_text(','.join(map(str, image)) + '\n')


if __name__ == '__main__':
    generate(Path(sys.argv[1]))
