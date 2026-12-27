"""Compile synthetic programs using the same PC in two independent headers."""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from arm_native import emit, inventory


def generate(path, pc, value, hints):
    # MOV eax, imm32. A and B differ only in the next guest page.
    code = b'\xb8' + value.to_bytes(4, 'little')
    rows = [dict(pc=pc, hex=code.hex(), retired=1)]
    blocks, spans, observed = inventory(rows, 1)
    assert list(blocks) == [pc] and spans == [(pc, code)]
    path.write_text('\n'.join(emit(blocks, spans, observed, warm=hints)) + '\n')


if __name__ == '__main__':
    a, b, c = map(Path, sys.argv[1:])
    generate(a, 0x100fff, 11, [0x100fff])
    generate(b, 0x100fff, 22, None)
    generate(c, 0x200000, 33, [0x200000])
