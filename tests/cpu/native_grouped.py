"""Generate overlapping synthetic profile rows to exercise grouped dispatch."""
from array import array
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from arm_native import emit, inventory, continuations
from native_frame import trace
from native_region import select

BASE = 0x100000
# CALL rax / PUSH -128 / POP rcx / JMP [rdi] / trap / INC eax / RET / trap
IMAGE = bytes.fromhex('ffd0 6a80 59 ff27 cc ffc0 c3 cc')

# Five return continuations for a shared routine. A nonzero RDI replaces
# the actual return word before the RET, overriding any prediction.
IMAGE = IMAGE.ljust(16, b'\xcc')
for _ in range(5):
    IMAGE += b'\xe8' + (48 - len(IMAGE) - 5).to_bytes(4, 'little')
IMAGE += bytes.fromhex('ffc2 cc')  # INC EDX at 41
IMAGE = IMAGE.ljust(48, b'\xcc') + bytes.fromhex('4885ff 7404 48893c24 ffc0 c3 cc')


def generate(header, image):
    # Deliberately omit offset 4. A short budget can publish it at runtime.
    rows = [dict(pc=BASE+j, hex=IMAGE[j:].hex(), retired=1) for j in (0, 5, 8, 10)]
    # Spill an input pointer, transfer to a scalar-copy leaf and RET twice.
    # The first external store may overwrite the second spill or either RET.
    caller = bytes.fromhex('4883ec18 48893424 488b3c24 e80f000000 4883c418 c3')
    leaf = bytes.fromhex('c5fa114424f8 c5fa114c24fc c5fa105c24f8 c5fa111f '
                         'c5fa106424fc c5fa116704 c3')
    program = IMAGE.ljust(64, b'\xcc') + caller.ljust(32, b'\xcc') + leaf
    # A third frame unpacks two dwords from a qword spill, computes
    # their sum and passes an address derived from the new RBP.
    outer = bytes.fromhex('55 4889e5 4883ec20 c5f91345f0 c5fa1045f0 c5fa104df4 '
                          'c5fa58c1 488d75e8')
    back = 64 - (160 + len(outer) + 5)
    outer += bytes([0xe8]) + back.to_bytes(4, 'little', signed=True)
    program = program.ljust(160, b'\xcc') + outer + bytes.fromhex('4883c420 5d c3')
    for j in (64, 76, 85, 96, 129, 160, 191, 201):
        rows.append(dict(pc=BASE+j, hex=program[j:].hex(), retired=1))
    # Repeated arithmetic loop with an internal call, stack aliases,
    # conditional exit and the carry from ADD consumed by DEC.
    loop = bytes.fromhex('8945fc 8b5dfc e815000000 ffc9 75f1')
    callee = bytes.fromhex('01d3 895df8 8b45f8 01f8 8945f4 8b55f4 c3')
    program = program.ljust(256, b'\xcc') + loop.ljust(32, b'\xcc') + callee
    for j in (256, 259, 267, 269, 288, 304):
        rows.append(dict(pc=BASE+j, hex=program[j:].hex(), retired=1))
    blocks, spans, observed = inventory(rows, len(rows))
    if not trace(blocks[BASE+64], blocks, continuations(blocks)):
        raise ValueError('frame specialization missing')
    if not trace(blocks[BASE+160], blocks, continuations(blocks)):
        raise ValueError('nested frame specialization missing')
    # Segment-dependent, truncated and indexed input pointers are ineligible.
    for load in ('64488b3c24', '8b3c24', '488b3c04'):
        alternate = caller.replace(bytes.fromhex('488b3c24'), bytes.fromhex(load))
        offset = alternate.index(b'\xe8')
        call = b'\xe8' + (32-offset-5).to_bytes(4, 'little')
        raw = (alternate[:offset]+call+alternate[offset+5:]).ljust(32, b'\xcc') + leaf
        temp, _, _ = inventory([dict(pc=BASE, hex=raw.hex(), retired=1)], 1)
        if trace(temp[BASE], temp, continuations(temp)):
            raise ValueError('unsound frame input')
    # Incomplete immutable metadata cannot authorize a return shortcut.
    gap = [(pc, data) for pc, data in spans if not pc <= BASE+41 < pc+len(data)]
    try:
        list(emit(blocks, gap, observed))
    except ValueError as error:
        if str(error) != 'unvalidated return continuation':
            raise
    else:
        raise ValueError('accepted missing continuation span')
    path = [BASE+256, BASE+288, BASE+267]
    if select(blocks, array('Q', (path+[0])*50), 1):
        raise ValueError('region crossed a dispatch boundary')
    regions = select(blocks, array('Q', path*100+[0]), 1)
    if regions.get(path[0]) != tuple((path*6)[:16]):
        raise ValueError('missing training path')
    output = '\n'.join(emit(blocks, spans, observed, regions))
    assert 'm.predict(' in output and 'm.recall(' in output
    header.write_text(output + '\n')
    image.write_text(f'constexpr uint64_t code = {BASE};\n'
                     'constexpr uint8_t program[] = {' + ', '.join(map(str, program)) + '};\n')


if __name__ == '__main__':
    generate(Path(sys.argv[1]), Path(sys.argv[2]))
