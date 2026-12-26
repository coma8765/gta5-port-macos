"""Generate overlapping synthetic profile rows to exercise grouped dispatch."""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from arm_native import emit, inventory

BASE = 0x100000
# CALL rax / PUSH -128 / POP rcx / JMP [rdi] / trap / INC eax / RET / trap
IMAGE = bytes.fromhex('ffd0 6a80 59 ff27 cc ffc0 c3 cc')


def generate(header, image):
    # 4, 5 and 10 are nested resume PCs reached after a budget or guard exit.
    rows = [dict(pc=BASE+j, hex=IMAGE[j:].hex(), retired=1) for j in (0, 4, 5, 8, 10)]
    blocks, spans, observed = inventory(rows, len(rows))
    header.write_text('\n'.join(emit(blocks, spans, observed)) + '\n')
    image.write_text(f'constexpr uint64_t code = {BASE};\n'
                     'constexpr uint8_t program[] = {' + ', '.join(map(str, IMAGE)) + '};\n')


if __name__ == '__main__':
    generate(Path(sys.argv[1]), Path(sys.argv[2]))
