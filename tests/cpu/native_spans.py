"""Generate synthetic fused blocks and an interior entry for Dispatcher tests."""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from arm_native import emit, fuse, inventory
from arm_static import discover
from arm_tables import targets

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
    '50 4889e2 48893a 59',             # PUSH, copy RSP, overwrite via alias, POP
    '488b4500 4889ea 48894d00',        # read, copy RBP, write needs its own grant
    '48890424 5c 488b0c24',            # POP RSP pivots to the stored address
    '48894500 4889ea 488b4d00 4889ee 488b5d04',  # covered then crossing
    '48894424f8 4889e2 e813000000',    # CALL overwrites the checked slot
    '488b0424 4889e2 c3',              # read and RET from the same slot
)

# MOV RDX,RDI reads the base without changing it. Keep the behavior checks
# independent of the number of proofs chosen by the ordinary block emitter.
DATA_CASES = (
    'ff07 8b07 4889fa 894704 8b4f04',      # INC and reload, then copy and reload
    '8b07 8b4f04 4889fa 894f08 8b5f08',    # read pair before a writable pair
    '8b4708 488b3f 8b07 8b4f04',           # MOV RDI,[RDI] replaces the base
    '8b07 4889fa 891e 8b0f',               # RSI store can alias both reads
    '8b8701002000 4889fa 8b8f05002000',    # UINT64_MAX + DATA + 1 wraps to DATA
    '8b07 40b780 8b0f',                    # MOV DIL,0x80 changes the low byte
)


def generate(path):
    rows = []
    image = bytearray()
    for j, text in enumerate(CASES + DATA_CASES):
        code = bytes.fromhex(text)
        pc = 0x100000 + j * 32
        image += code.ljust(32, b'\xcc')
        rows.append(dict(pc=pc, retired=1, hex=code.hex()))
    # Enter at the first load, skipping the NOP and the initial store.
    rows.append(dict(pc=0x100004, retired=1, hex=image[4:13].hex()))
    blocks, spans, observed = inventory(rows, len(rows))
    assert len(blocks) == len(CASES) + len(DATA_CASES)
    grouped = [[len(g['uses']) for g in fuse(seq)] for seq in list(blocks.values())[:len(CASES)]]
    assert grouped == [[4], [4], [], [2], [2], [2, 2], [2], [2], [], [],
                       [2], [], [], [2], [2], [2]], grouped
    for j in (8, 9, 11, 12, 13):
        seq = blocks[0x100000 + j * 32]
        assert len(fuse(seq, stack_singles=True)) == 2
    # Short budgets exercise the per-instruction checked resume path.
    for j in range(10, len(blocks)):
        observed.update(i.address for i, *_ in blocks[0x100000 + j * 32])
    # A guarded absolute table points into an existing straight-line path.
    # The first ADD straddles the page. Its interior bytes are never legal entries.
    base, table = 0x100000, 1056
    image.extend(b'\xcc' * (1024-len(image)))
    image.extend(bytes.fromhex('89 c1 48 89 4d f8 83 e8 01 77 0e 48 8b 7d f8 48 8d 15'))
    image.extend((table - len(image) - 4).to_bytes(4, 'little', signed=True))
    image.extend(bytes.fromhex('ff 24 fa cc'))
    image.extend(b'\xcc' * (table-len(image)))
    for offset in (4095, 4096):
        image.extend((base+offset).to_bytes(8, 'little'))
    image.extend(b'\xcc' * (4094-len(image)))
    image.extend(bytes.fromhex('90 83 c0 01 83 c0 02 cc'))
    static = discover(image, base, base+4094, seeds=[(1024, 'symbol')], providers=(targets,))
    extra, ranges, starts = inventory(static, len(static))
    blocks.update(extra)
    spans.extend(ranges)
    observed.update(starts)
    path.write_text('\n'.join(emit(blocks, spans, observed, offsets={}, data_offsets=True)) + '\n')
    path.with_suffix('.inc').write_text(','.join(map(str, image)) + '\n')


if __name__ == '__main__':
    generate(Path(sys.argv[1]))
