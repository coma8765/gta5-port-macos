"""Compile synthetic programs using the same PC in two independent headers."""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from arm_native import emit, inventory


def generate(path, pc, value, hints, *, bridge=False):
    # MOV eax, imm32. A and B differ only in the next guest page.
    code = b'\xb8' + value.to_bytes(4, 'little')
    rows = [dict(pc=pc, hex=code.hex(), retired=1)]
    blocks, spans, observed = inventory(rows, 1)
    assert list(blocks) == [pc] and spans == [(pc, code)]
    bridges = ()
    options = {}
    if bridge:
        # NOP, VCVTTSS2SI eax,xmm1 spanning two pages, DEC eax.
        rows += [dict(pc=pc+4094, hex='90', retired=1), dict(pc=pc+4099, hex='ffc8', retired=1)]
        # Compiled NOP, isolated NOP prefix, crossing CALL, NOP continuation and RET callee.
        rows += [dict(pc=pc+8189, hex='90', retired=1), dict(pc=pc+8196, hex='90', retired=1),
                 dict(pc=pc+8200, hex='c3', retired=1)]
        # A direct CALL to the RET on the third page, across two mappings.
        call = b'\xe8' + (8200 - 85).to_bytes(4, 'little')
        rows.append(dict(pc=pc+80, hex=call.hex(), retired=1))
        # Effectful comparison. Load lhs, record it, subtract rhs, return.
        rows.append(dict(pc=pc+128, hex='8b0789022b06c3', retired=1))
        # Enter the graph root through an ordinary JMP as well as by lookup.
        # A denied second store can retry per operand only on the owner path.
        from native_graph import Block, Graph
        rows += [dict(pc=pc+62, hex='eb00', retired=1),
                 dict(pc=pc+64, hex='48890648894608eb00', retired=1),
                 dict(pc=pc+73, hex='ffe2', retired=1)]
        graph = Graph((0,), (Block(pc+64, 3, 9, 'direct', (1,)),
                            Block(pc+73, 1, 2, 'indirect', ())))
        options = dict(graphs=[graph], offsets={}, frame_offsets=True, state_transfer=True,
                       data_offsets=True, arm_runtime=True, compiled_services=True)
        blocks, spans, observed = inventory(rows, len(rows))
        extra, bridge_spans, _ = inventory([dict(pc=pc+4095, hex='c5fa2cc1', retired=0),
                                           dict(pc=pc+8190, hex='90e804000000', retired=0)], 2)
        bridges = sorted(extra.items())
        image = bytearray(8201)
        for start, data in spans + bridge_spans:
            image[start-pc:start-pc+len(data)] = data
        image[160:167] = image[128:135]
        options['image'] = pc, image
    path.write_text('\n'.join(emit(blocks, spans, observed, warm=hints, bridges=bridges, **options)) + '\n')


if __name__ == '__main__':
    a, b, c = map(Path, sys.argv[1:])
    generate(a, 0x100fff, 11, [0x100fff])
    generate(b, 0x100fff, 22, None)
    generate(c, 0x200000, 33, [0x200000], bridge=True)
