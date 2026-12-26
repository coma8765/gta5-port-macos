"""Build matching ordinary/graph dispatchers from synthetic x86 blocks only."""
from pathlib import Path
import sys

root = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(root / 'tools'))
import arm_native as arm
from native_graph import Graph, Block


BASE = 0x100000
# Each fixture occupies one 256-byte slot. Gaps are unmapped in the block table.
PROGRAMS = [
    # CALL a diamond, spilling via RBP. The [rsi] write may alias either
    # spill, both spills, or the CALL's actual return word.
    [(0, '8945fc 8b5dfc e835000000 ffc9 75f1'),
     (64, 'f7c101000000 7404 01d3 eb02 29d3 895df8 8b45f8 01f8 4c8906 c3')],
    # YMM load, scalar FP add, truncation to EAX, compare, JA, narrow
    # aligned store and wide unaligned store. FP helpers may refuse midway.
    [(0, 'c5fc1006 c5fa58ca eb16'),
     (32, 'c5fa2cc1 c5f82ecb 7716 29d0 eb22'),
     (64, '01d0 eb0c'),
     (80, 'c5f8290f c5fc114720 8945f8 eb02'),
     (96, 'ffc9 759c')],
    # A non-affine update of both stack bases. No entry-relative stack
    # grant can authorize the stores to the new locations.
    [(0, '8945fc 8b45fc 50 5a eb16'),
     (32, '488b2e 4889dc eb18'),
     (64, '8955fc 8b45fc 50 5a eb16'),
     (96, 'ffc9 759c')],
    # ADC consumes carry, DIV has implicit GPR outputs and can decline.
    # SETB and CMOV test flag propagation across block boundaries.
    [(0, '11d0 0f92c3 eb19'),
     (32, '0f420f 31d2 eb19'),
     (64, '41f7f1 6bd203 eb18'),
     (96, '0117 0f9506 eb19')],
    # Indirect side exit. A target is guest data even if a prior run
    # has reached a generated entry with the same address.
    [(0, '01d0 eb1c'),
     (32, '8955fc eb1b'),
     (64, '8b5dfc eb1b'),
     (96, '41ffe2')],
    # The FP helper writes EBP through a reference, with no assignment
    # expression in emitted code. It must invalidate any old RBP proof.
    [(0, '8945fc 8b45fc eb18'),
     (32, 'c5fa2cec eb1a'),
     (64, '8955fc 8b45fc eb18'),
     (96, '01f0 eb1c')],
    # One shared RSP proof per iteration. SUB shifts the next iteration
    # by eight bytes, so the loop edge cannot retain the old proof.
    [(0, '48894424f8 488b5424f8 eb14'),
     (32, '48895424f0 4c8b4424f0 eb14'),
     (64, '4c894424e8 4c8b4c24e8 eb14'),
     (96, '488b4424f8 4883ec08 ffc9 7593')],
    # With equal edge weights the lower-address arm determines the join
    # displacement. The other arm must refresh its proof before the join.
    [(0, '48894424f8 488b5424f8 f7c101000000 742e '
         '4883ec20 48895424f8 4c8b4424f8 eb3e'),
     (64, '48895424f0 4c8b4424f0 eb14'),
     (96, 'ffc0 4c894424e8 4c8b4c24e8 eb12'),
     (128, '4c894c24e0 4c8b5424e0 eb14')],
    # MOV RSP,RBX splits two independent proofs. A refused refresh must
    # replay the destination (INC EAX) exactly once before the first store.
    [(0, '48894424f8 488b5424f8 eb14'),
     (32, '48895424f0 4c8b4424f0 4889dc eb11'),
     (64, 'ffc0 4c894424f8 4c8b4c24f8 eb12'),
     (96, '4c894c24f0 4c8b5424f0 eb14')],
    # Scalar XMM loads preserve YMMH. Their dirty bits must survive
    # a checked arithmetic helper, short exits and a failed second load.
    [(0, 'c57a1006 eb1a'),
     (32, 'c5fb104e08 eb19'),
     (64, 'c5ba58d3 eb1a'),
     (96, 'c5fa1117 c5f9134f08 ffc9 7593')],
    # Nested stack adjustments. The last external store can replace
    # the actual return slot after the leaf has restored RSP.
    [(0, '4883ec10 48890424 e833000000 4883c410 eb6d'),
     (64, '4883ec08 48891424 eb16'),
     (96, '4883c408 4c8906 c3')],
    # SUB drives JB, SETB and ADC. INC preserves the carry from ADD.
    [(0, '4883ec01 eb1a'),
     (32, '721e 0f92c3 eb39'),
     (64, '0f92c3 eb1b'),
     (96, '11d0 4883c401 ffc2 eb16')],
    # A failing comparison, memory RMW or FP helper must expose the
    # latest completed adjustment even with no successful flag reader.
    [(0, '4881c4ffffff7f eb17'),
     (32, '483b06 eb1b'),
     (64, '4883ec10 480107 eb17'),
     (96, '4883c408 c5f82ed3 eb16')],
    # Negative and zero immediates, ESP/SP partial writes, then an RSP
    # pivot that must not alter the operand saved for deferred flags.
    [(0, '4883c401 eb1a'),
     (32, '0f90c1 4883c4ff eb17'),
     (64, '4883ec00 83c402 6683ec01 eb13'),
     (96, '4883ec09 4889dc eb17')],
]


def program():
    image = bytearray([0xcc] * 4096)
    rows = []
    for j, fragments in enumerate(PROGRAMS):
        for offset, raw in fragments:
            code = bytes.fromhex(raw)
            start = 256*j + offset
            image[start:start+len(code)] = code
            for i in arm.decoder.disasm(code, BASE+start):
                rows.append(dict(pc=i.address, hex=code[i.address-BASE-start:].hex(), retired=100))
    blocks, spans, observed = arm.inventory(rows, len(rows))
    if sum(len(data) for _, data in spans) != sum(len(bytes.fromhex(raw)) for p in PROGRAMS for _, raw in p):
        raise ValueError('unlowered graph test instruction')
    graphs = []
    for j in range(len(PROGRAMS)):
        start = BASE + 256*j
        pcs = [pc for pc in blocks if start <= pc < start+256]
        nodes = []
        for pc in pcs:
            seq = blocks[pc]
            last, _, edges, cc = seq[-1]
            if last.mnemonic == 'ret':
                kind, possible = 'ret', [start+(13 if j == 10 else 11)]
            elif not edges:
                kind, possible = 'indirect', []
            elif cc is not None:
                kind, possible = 'branch', edges
            else:
                kind = 'call' if last.mnemonic == 'call' else 'direct'
                possible = edges[:1]
            targets = tuple(pcs.index(q) for q in possible if q in pcs)
            nodes.append(Block(pc, len(seq), last.address+last.size-pc, kind, targets))
        roots = (0, pcs.index(start+11)) if not j else (0,)
        seen = set(roots)
        for _ in nodes:
            seen.update(v for u in tuple(seen) for v in nodes[u].successors)
        if len(nodes) < 4 or len(seen) != len(nodes):
            raise ValueError(f'bad synthetic graph {j}: {nodes}')
        graphs.append(Graph(roots, tuple(nodes)))
    return image, blocks, spans, observed, graphs


def generate(folder):
    image, blocks, spans, observed, graphs = program()
    # Deterministic cancellation after the Nth admitted block, before the
    # following guard. Only the synthetic copies receive this test hook.
    source = (root / 'src/cpu/arm_native.cpp').read_text()
    hook = 'void record_entry([[maybe_unused]] uint64_t start) {'
    if source.count(hook) != 1:
        raise ValueError('missing block-entry hook')
    source = source.replace(hook, hook + '''
        if (cancel_after && !--cancel_after)
            std::atomic_ref(cancel).store(1, std::memory_order_relaxed);''')
    for name, plans in [('ordinary', ()), ('selected', graphs), ('granted', graphs), ('offset', graphs)]:
        header = f'native_graph_{name}.hpp'
        output = '\n'.join(arm.emit(blocks, spans, observed, graphs=plans, stack=name == 'granted',
                                    offsets={} if name == 'offset' else None))
        if plans and 'prior_sp = regs[4]; pending_delta = 2147483647;' not in output:
            raise ValueError('fixture missing deferred stack arithmetic')
        if name == 'granted' and 'entry4 =' not in output:
            raise ValueError('fixture missing graph stack grant')
        (folder / header).write_text(output + '\n')
        (folder / f'native_graph_{name}.cpp').write_text(
            '#define PS5_ARM_OFFSET_STATS 1\n'
            f'#define arm_native arm_graph_{name}\n#define RUN_GRAPH {name}\n'
            f'#define PS5_ARM_NATIVE_HEADER "{header}"\nstatic unsigned cancel_after;\n'
            + source + '\n#include "native_graph_state.hpp"\n')
    payload = ','.join(map(str, image))
    (folder / 'native_graph_image.hpp').write_text('constexpr uint8_t image[] = {'+payload+'};\n')


if __name__ == '__main__':
    generate(Path(sys.argv[1]))
