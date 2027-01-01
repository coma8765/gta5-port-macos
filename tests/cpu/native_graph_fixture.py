"""Build matching ordinary/graph dispatchers from synthetic x86 blocks only."""
from contextlib import nullcontext
from functools import partial
from pathlib import Path
import sys
from unittest.mock import patch

root = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(root / 'tools'))
import arm_native as arm
import native_graph_emit
from native_graph import Graph, Block, select_static


BASE = 0x100000
DATA = 0x200000


def rip(slot, offset, opcode, target):
    end = BASE + slot*256 + offset + len(bytes.fromhex(opcode)) + 4
    return opcode + (target-end).to_bytes(4, 'little', signed=True).hex()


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
    # Scalar VEX loads clear YMMH. Their dirty bits must survive
    # a checked arithmetic helper, short exits and a failed second load.
    [(0, 'c57a1006 eb1a'),
     (32, 'c5fb104e08 eb19'),
     (64, 'c5ba58d3 eb1a'),
     (96, 'c5fa1117 c5f9134f08 ffc9 7593')],
    # Load XMM8, jump, copy RDX to RAX, then refuse VAESDEC at +35
    # when YMM0's upper half is nonzero. The later store must not run.
    [(0, 'c57a1006 eb1a'),
     (32, '4889d0 c4c279dec0 eb16'),
     (64, '488907 eb1b'),
     (96, 'ffc1 eb1c')],
    # Both arms redefine XMM8, with different widths. A VMOVLPD store
    # can alias the next load. Pass through an RSP proof and an FP helper,
    # then join one pending definition and one already published value.
    [(0, 'c57b1006 f7c101000000 7414 c57a1003 eb2e'),
     (32, 'c57b1003 eb1a'),
     (64, 'c5791307 4c89d4 eb17'),
     (96, 'c57a1006 c57b114424f8 eb14'),
     (128, 'c5ba58d3 f7c201000000 7414 c57b1003 c57a114710 eb29'),
     (160, 'ffc0 eb1c'),
     (192, 'c578134708 eb19')],
    # RDI can overwrite a fixed operand. Keep the first XMM8 value
    # pending until a later VMOVSS supersedes it or a check declines.
    [(0, rip(12, 0, 'c57b1005', DATA+4088) + ' eb16'),
     (32, rip(12, 32, '488b05', DATA+8184) + ' 4c8907 eb14'),
     (64, rip(12, 64, '8b15', DATA+8188) + rip(12, 70, 'c57a1005', DATA+8184) + ' eb10'),
     (96, 'c5791306 ' + rip(12, 100, '4c8b0d', DATA+4093) + ' eb13')],
    # A crossing read needs both pages. The final operand uses a
    # separate mapping that can be revoked or replaced between runs.
    [(0, rip(13, 0, '8b0d', DATA+4092) + ' eb18'),
     (32, rip(13, 32, '4c8b0d', DATA+4094) + ' eb17'),
     (64, rip(13, 64, 'c57b1005', DATA+8184) + ' eb16'),
     (96, rip(13, 96, '488b1d', DATA+8192) + ' eb17')],
]

# The fallthrough stores EAX and clobbers it before a faultable flag
# overwrite. The taken arm needs CF through INC, then ADC and parity.
# Both paths can join at SUB and take its conditional back edge.
FLAG_CASES = ('38d0 72', '6629d0 7c', '01d0 74', '4885d0 78',
              '4821d0 75', '09d0 7e', '31d0 7d', '4839d0 7f')
FLAG_BASE = len(PROGRAMS)
for prefix in FLAG_CASES:
    end = len(bytes.fromhex(prefix)) + 1
    PROGRAMS.append([
        (0, f'{prefix} {32-end:02x} 8907 89d8 3b06 74{64-end-8:02x} 41ffe2'),
        (32, 'ffc3 11d3 7a1a eb18'),
        (64, '83e901 75bb'),
    ])

# A single faultable node with three incoming states. The first edge
# defers CMP, the second defers TEST and the third has already run INC.
PROGRAMS.append([(0, '39d0 723c 85db 7938 ffc1 eb34'),
                 (64, '8b06 83c001 eb19'), (96, '41ffe2')])

# A join whose minimum prior charge and minimum visit count come from
# different predecessors. The first instruction at the join may fault.
PROGRAMS.append([(0, '85c9 741c ffc0 ffc0 ffc0 ffc0 eb32'),
                 (32, 'eb0e'), (48, 'eb0e'), (64, '8b1e 41ffe2')])


# The stack SUB survives a store, CALL, two transparent blocks and RET.
# The next ADD is itself overwritten by SUB before the backedge.
PROGRAMS.append([(0, '4883ec08 8906 e835000000 4883c408 83e901 75ec'),
                 (64, '4c8907 eb1b'), (96, '8b1e eb1c'), (128, 'c3')])

# A 16-bit writer precedes a faultable load and byte CMP. The taken arm
# defers through a store. ADC on the other path needs concrete carry.
PROGRAMS.append([(0, '6629d0 8b06 38d8 7217 11d0 eb13'),
                 (32, '8907 eb1c'), (64, '31d2 eb1c')])


# Three producers reach a pair of transparent blocks. The final CMP
# can replace the incoming arithmetic flags after the store.
PROGRAMS.append([(0, '39d0 721c 85d2 7418 ffc1 eb14'), (32, '8b1e eb1c'),
                 (64, '8907 eb1c'), (96, '3b06 41ffe2')])


# Derive a local frame from the checked RSP interval. An arbitrary store
# can replace the saved RBP before POP. The two subsequent blocks must
# bind their operands from that live value and share only the new proof.
PROGRAMS.append([(0, '55 4889e5 4883ec08 48890424 eb12'),
                 (32, '8945f8 488b45f8 4c8906 eb14'),
                 (64, '4883c408 5d eb19'),
                 (96, '8955f8 eb1b'), (128, '8b45f8 01f8 eb19')])


# Both destinations need the freshly loaded frame. A failed bind must
# publish the pending scalar and the CMP flags before retrying the store.
PROGRAMS.append([(0, '488b2e c57a1007 39d0 7415 c57a1145f8 01f8 eb2c'),
                 (32, 'c57a1145fc 29d0 eb17'), (64, '8b45f8 eb1b')])


# A transparent join carries either subtraction or logic flags through
# the same RBP reload. A frame miss must use the incoming discriminator.
PROGRAMS.append([(0, '85c9 741c 29d0 eb38'), (32, '31c0 eb1c'),
                 (64, '488b2e eb1b'), (96, '8945f8 01d0 eb19')])


# A copy of the guest pointer between reads breaks ordinary fusion but
# leaves RSI stable. Consume the payload and follow the next guest link.
PAIR = '488b4610 4889f2 488b7608 4801c3 eb10'
PROGRAMS.append([(0, PAIR), (32, PAIR), (64, PAIR), (96, 'ffc9 759c')])

# The second store can fault after the first one commits. On success a
# store through RDI can alias the second load in the following pair.
PROGRAMS.append([(0, '48894608 4889f2 48895e10 eb13'),
                 (32, '488b4608 4c8907 4889f2 488b5e10 eb10'),
                 (64, '488b4610 eb1a'), (96, '488b7e08 eb1a')])

# Clobber SIL or reload RSI before the join. Read around DIV, which
# implicitly changes the base in RAX even though its operand is R9D.
PROGRAMS.append([(0, '8b06 85c9 741a 4088d6 488b1e eb32'), (32, '488b37 eb1b'),
                 (64, '894604 4889f0 488b1e eb15'),
                 (96, '488b38 31d2 41f7f1 488b7008 eb12')])

# Ordinary fusion already groups these stores. Its early refusal must
# not hide the first committed store on the experimental retry path.
PROGRAMS.append([(0, '48894608 48895e10 eb16'), (32, '488b4608 eb1a'),
                 (64, '488b5e10 eb1a'), (96, '4889f2 eb1b')])

# The suffix must use the new SIL. A failed probe cannot repeat INC
# and its observable store or miss the first load before a fence.
PROGRAMS.append([(0, '48ffc0 488907 4088d6 488b4608 4889f2 488b5e10 eb0a'),
                 (32, '4889c1 eb1b'), (64, '4889d8 eb1b'), (96, '4889da eb1b')])

# Copying RBP to RCX splits two nearby ordinary guards. The next block
# reads the last eight bytes of a 1024-byte frame. On a failed proof
# both initial loads must still complete before a fault at that edge.
FRAME_SLOT = len(PROGRAMS)
PROGRAMS.append([(0, '488b4500 4889e9 488b5d08 eb13'),
                 (32, '488b95f8030000 eb17'),
                 (64, '488b7508 eb1a'), (96, '488b7d00 eb1a')])
# A selected producer and consumer pass zero-extended EAX and ADD's carry.
TRANSFER_SLOT = len(PROGRAMS)
PROGRAMS.append([(0, '89f8 83c001 eb19'),
                 (32, '4889c2 721b 488916 eb36'), (64, '48895608 eb1a')])

# A VMOVSS reload must clear bits 63:32 from the preceding VMOVSD.
# Both streams cross the disjoint XMM4 <- XMM0 copy. AX and BL arrive
# dirty on different paths. Legacy MOVSS merges XMM9 into XMM1 before SQRTSS.
PROGRAMS.append([(0, '88d0 c57b1007 c57b104f08 c57a1006 c57a104f10 c5f810e0 7206 6689d0 eb21'),
                 (32, '88d3 eb1c'), (64, 'c57a1107 f3410f10c9 c5f251cb eb11'), (96, '48894708 c5f8114f10 eb15')])


# Six distinct checks, including a write observable through an alias.
# Swap RSI and RDI after the final load to force fresh admission each lap.
OBJECT_SLOT = len(PROGRAMS)
PROGRAMS.append([(0, '48894608 eb1a'), (32, '48895e10 eb1a'),
                 (64, '488b4608 eb1a'), (96, '488b5e10 eb1a'),
                 (128, '488b5608 eb1a'), (160, '4c8b4610 4889f2 4889fe 4889d7 ffc9 0f854bffffff')])

# CMP EDX,1 -> ADC RAX,-1 -> SBB R8D,R8D -> SETB BL across graph edges.
CARRY_SLOT = len(PROGRAMS)
PROGRAMS.append([(0, '83fa01 eb1b'), (32, '4883d0ff eb1a'),
                 (64, '4519c0 eb1b'), (96, '0f92c3 eb1b')])


# Enter either root. Both values cross CALL. The callee stores through
# potential aliases before replacing both values and returning to the join.
SCALAR_SLOT = len(PROGRAMS)
PROGRAMS.append([(0, 'c57b1006 c57a100b eb36'), (32, 'c57a1006 c57b100b eb16'),
                 (64, 'e83b000000 c57b114424f8 c57b114c24f0 c4e3610a1604 eb67'),
                 (128, 'c57b1107 c57b114f08 c57a1006 c57b100b c3')])


def scalar_loop(single=False, barrier=False):
    # Four blocks of stack transfers. Only the two-stream loop without
    # a legacy reader can discard three more register writes per lap.
    images = []
    for pos in range(0, 128, 32):
        reg = '44' if single else '4c'
        read_a, store_a = f'c57b104424{pos:02x}', f'c57b114424{pos+16:02x}'
        read_b, store_b = f'c57a10{reg}24{pos+8:02x}', f'c57a11{reg}24{pos+24:02x}'
        body = read_a + (store_a + read_b if single else read_b + store_a) + store_b
        if barrier:
            body += ' f3410f10c9'
        size = len(bytes.fromhex(body))
        if pos < 96:
            tail = f'eb{30-size:02x}'
        else:
            tail = 'ffc9 0f85' + (-pos-size-8).to_bytes(4, 'little', signed=True).hex()
        images.append((pos, body + ' ' + tail))
    return images


PROGRAMS.extend([scalar_loop(single=True), scalar_loop(), scalar_loop(barrier=True)])


def static_loop():
    images = [(128, 'c3')]
    for pc in range(0, 128, 16):
        rel = (128-pc-5).to_bytes(4, 'little')
        tail = 'eb00 75fe ffe0' if pc == 112 else 'ffe0'
        images.append((pc, 'e8'+rel.hex()+tail))
    return images


def static_cycles():
    # Enter either side of the INC/DEC cycle, then exit to checked UD2.
    # The second program nests a DEC EDX self-loop in a DEC ECX loop.
    return [(160, '85d2 7404 ffc0 eb00 ffc9 75f8 0f0b'),
            (192, '89c2 eb00 ffca 75fc ffc9 75f4')]


def program():
    # Three trips around CALL, RET and a conditional backedge. The callee
    # can rewrite its live return word through RSI. The next slot stays
    # outside the graph: linked JMP, indirect JMP R10, then a final store
    # and JMP to the stop. The alternate RET path rejoins at DEC ECX.
    loop = [(0, '48890f eb01'), (6, 'e815000000 ffc9 75f1 e9ec000000'),
            (32, '4c8906 c3')]
    linked = [(0, '41ffe2'), (16, '488907 eb1b'), (32, 'e9e6feffff'), (48, 'ffc0')]
    programs = (*PROGRAMS, loop, linked, static_loop() + static_cycles())
    image = bytearray([0xcc] * (4096 * ((len(programs)+15)//16)))
    rows = []
    for j, fragments in enumerate(programs):
        for offset, raw in fragments:
            code = bytes.fromhex(raw)
            start = 256*j + offset
            image[start:start+len(code)] = code
            for i in arm.decoder.disasm(code, BASE+start):
                rows.append(dict(pc=i.address, hex=code[i.address-BASE-start:].hex(), retired=100))
    stats = {}
    blocks, spans, observed = arm.inventory(rows, len(rows), stats=stats)
    # Only the checked UD2 after the irreducible cycle is absent.
    total = sum(len(bytes.fromhex(raw)) for p in programs for _, raw in p)
    if stats['ud2'] != 1 or sum(len(data) for _, data in spans) + 2 != total:
        raise ValueError('unlowered graph test instruction')
    graphs = []
    for j in range(len(PROGRAMS)+1):
        start = BASE + 256*j
        pcs = [pc for pc in blocks if start <= pc < start+256]
        nodes = []
        for pc in pcs:
            seq = blocks[pc]
            last, _, edges, cc = seq[-1]
            if last.mnemonic == 'ret':
                kind, possible = 'ret', [start + (69 if j == SCALAR_SLOT else 11)]
            elif not edges:
                kind, possible = 'indirect', []
            elif cc is not None:
                kind, possible = 'branch', edges
            else:
                kind = 'call' if last.mnemonic == 'call' else 'direct'
                possible = edges[:1]
            targets = tuple(pcs.index(q) for q in possible if q in pcs)
            nodes.append(Block(pc, len(seq), last.address+last.size-pc, kind, targets))
        roots = (0, pcs.index(start+11)) if j in (0, 24, len(PROGRAMS)) else (0,)
        if j == SCALAR_SLOT:
            roots = (0, pcs.index(start+32))
        seen = set(roots)
        for _ in nodes:
            seen.update(v for u in tuple(seen) for v in nodes[u].successors)
        if len(nodes) < 4 or len(seen) != len(nodes):
            raise ValueError(f'bad synthetic graph {j}: {nodes}')
        graphs.append(Graph(roots, tuple(nodes)))
    start = BASE + 256*(len(programs)-1)
    subset = {pc: seq for pc, seq in blocks.items() if pc >= start}
    graphs.extend(select_static(subset, spans, arm.continuations(subset), start, policy='structural'))
    return image, blocks, spans, observed, graphs


def generate(folder, memory_stats=False):
    image, blocks, spans, observed, graphs = program()
    # Deterministic cancellation after the Nth admitted block, before the
    # following guard. Only the synthetic copies receive this test hook.
    source = (root / 'src/cpu/arm_native.cpp').read_text()
    def instrument(hook, replacement):
        nonlocal source
        if source.count(hook) != 1:
            raise ValueError(f'missing synthetic hook: {hook}')
        source = source.replace(hook, replacement)

    hook = 'void record_entry([[maybe_unused]] uint64_t start) {'
    instrument(hook, hook + '''
        if (cancel_after && !--cancel_after)
            std::atomic_ref(cancel).store(1, std::memory_order_relaxed);''')
    # Capture the actual failed operand before recovery, independently
    # of the PC and balance returned by Dispatcher::execute.
    instrument('struct Machine {', '''struct Machine {
    inline static uint64_t denied_address, exit_left;
    inline static unsigned denied_width;
    inline static bool exit_refused, object_study;''')
    instrument('return windows.select(addr).access<Write>(memory, addr, size);', '''
        auto* p = windows.select(addr).access<Write>(memory, addr, size);
        if (Write && !p) { denied_address = addr; denied_width = size; }
        return p;''')
    instrument('blocks += m.blocks;', '''blocks += m.blocks;
    Machine::exit_left = m.left;
    Machine::exit_refused = m.refused;''')
    # Keep the original ordinary dispatcher for disabled-mode comparisons.
    # The independent checked oracle authorizes each data operand in order.
    fuse = arm.fuse

    def stack_only(*args, **kwargs):
        return [g for g in fuse(*args, **kwargs) if g['base'] in (4, 5)]

    for name in ('ordinary', 'checked', 'selected', 'granted', 'offset', 'lazy', 'lazy_offset',
                 'accounted', 'accounted_granted', 'accounted_lazy_offset', 'flow', 'accounted_flow_offset',
                 'accounted_frame_lazy_offset', 'accounted_frame_flow_offset', 'accounted_frame_flow_data_offset',
                 'transfer', 'transfer_data'):
        plans = () if name in ('ordinary', 'checked') else graphs
        lazy = 'lazy' in name
        transfer = name.startswith('transfer')
        flow = 'flow' in name or transfer
        granted = name.endswith('granted')
        accounted = name.startswith('accounted') or transfer
        # Keep dispatch instrumentation out of the timed controls.
        diagnostic = name in ('ordinary', 'selected', 'accounted') or (memory_stats and 'data' in name)
        data = 'data' in name
        frame = 'frame' in name or name == 'transfer_data'
        offsets = {} if name.endswith('offset') or transfer else None
        header = f'native_graph_{name}.hpp'
        context = nullcontext()
        if name == 'checked':
            context = patch.object(arm, 'fuse', stack_only)
        elif name == 'transfer_data':
            context = patch.object(native_graph_emit, 'emit', partial(native_graph_emit.emit, object_study=True))
        with context:
            output = '\n'.join(arm.emit(blocks, spans, observed, graphs=plans, stack=granted, dispatch_stats=diagnostic,
                                        offsets=offsets, lazy_flags=lazy, state_transfer=transfer,
                                        edge_accounting=accounted, flag_flow=flow, frame_offsets=frame,
                                        data_offsets=data))
        if data:
            body = output.split(f'void graph{BASE + 30*256}(Machine& m) {{', 1)[1].split('\nstatic ', 1)[0]
            if body.count('m.proven_ram<') != 3:
                raise ValueError('expected one proof per dependent load pair')
        if transfer:
            start = BASE + TRANSFER_SLOT*256
            body = output.split(f'void graph{start}(Machine& m) {{', 1)[1].split('\nstatic ', 1)[0]
            if ('uint32_t(flag_a + flag_b) < flag_a' not in body or 'regs[0] = m.r[0];' in body or
                    'std::memcpy(regs,' in body or 'regs[2] = ' not in body):
                raise ValueError('missing direct carry or integer transfer')
            body = output.split(f'void graph{start+256}(Machine& m) {{', 1)[1].split('\nstatic ', 1)[0]
            after_copy = body.partition('fp::copy<0>(m, 4, 0);')[2]
            if not any('m.write<4>(' in line and ', scalar)' in line for line in after_copy.splitlines()):
                raise ValueError('missing scalar forwarding through vector copy')
        if ('frame_proof = proof +' in output) != frame:
            raise ValueError('incorrect frame derivation mode')
        if output.count('uint64_t credit = m.left, visits = 0;') != len(graphs) * accounted:
            raise ValueError('incorrect accounting mode in graph fixture')
        if accounted and ('--left;' in output or 'credit -=' not in output or 'visits +=' not in output):
            raise ValueError('missing edge adjustments')
        if lazy or flow:
            for j in range(FLAG_BASE, FLAG_BASE + len(FLAG_CASES) + 1):
                body = output.split(f'void graph{BASE + j*256}(Machine& m) {{', 1)[1].split('\nstatic ', 1)[0]
                if not any(marker in body.split('L1:', 1)[0] for marker in ('deferred_add(', 'deferred_logic(')):
                    raise ValueError(f'flag case {j} did not exercise deferral')
                if j == FLAG_BASE + len(FLAG_CASES) and (
                        'deferred_logic(' not in body or 'deferred_add(' not in body):
                    raise ValueError('mixed join missing a deferred predecessor')
        elif 'deferred_add(' in output or 'deferred_logic(' in output:
            raise ValueError('lazy flags in control dispatcher')
        if flow:
            for j in (24, 25):
                body = output.split(f'void graph{BASE + j*256}(Machine& m) {{', 1)[1].split('\nstatic ', 1)[0]
                if 'deferred_add(' not in body.split('L0: {', 1)[1].split('\n}', 1)[0]:
                    raise ValueError('inactive graph flag flow')
        if name == 'accounted_frame_flow_offset':
            body = output.split(f'void graph{BASE + 29*256}(Machine& m) {{', 1)[1].split('\nstatic ', 1)[0]
            if not all(x in body for x in ('flag_tag ==', 'frame_proof = m.stack_ram', 'goto F', 'deferred_logic(')):
                raise ValueError('missing mixed frame recovery')
        if granted != ('entry4 =' in output):
            raise ValueError('incorrect stack grant policy in graph fixture')
        marker = 'm.publish_scalar(8, scalar)'
        if offsets is not None:
            body = output.split(f'void graph{BASE + 11*256}(Machine& m) {{', 1)[1].split('\nstatic ', 1)[0]
            transfers = [line for line in body.splitlines() if ', scalar)' in line]
            if not all(any(s in line for line in transfers) for s in (marker, 'm.read<4>(', 'm.read<8>(', 'm.write<')):
                raise ValueError('missing scalar forwarding in graph fixture')
            for j, targets in [(12, [4088, 8184, 8188, 8184]), (13, [4092, 8184, 8192])]:
                body = output.split(f'void graph{BASE + j*256}(Machine& m) {{', 1)[1].split('\nstatic ', 1)[0]
                if (body.count('m.fixed_read<') != len(targets) or
                        any(body.count(f'm.fixed_read<0x{DATA+t:x}ULL>()') != targets.count(t) for t in targets)):
                    raise ValueError('unexpected fixed read selection')
            if 'fixed_read_pages{0x201000ULL, 0x200000ULL, 0x202000ULL}' not in output:
                raise ValueError('unexpected fixed read page order')
        elif marker in output or 'm.fixed_read<' in output:
            raise ValueError('offset optimization in control dispatcher')
        (folder / header).write_text(output + '\n')
        definitions = '#define PS5_ARM_DISPATCH_STATS 1\n' if diagnostic else ''
        (folder / f'native_graph_{name}.cpp').write_text(definitions +
            '#define PS5_ARM_OFFSET_STATS 1\n'
            f'#define arm_native arm_graph_{name}\n#define RUN_GRAPH {name}\n'
            f'#define PS5_ARM_NATIVE_HEADER "{header}"\nstatic unsigned cancel_after;\n'
            + source + '\n#include "native_graph_state.hpp"\n')
    payload = ','.join(map(str, image))
    # Single-step the same bytes with the checked decoder. The table
    # identifies instruction widths and block starts, never successors.
    sizes = [0]*512
    for pc, seq in blocks.items():
        if BASE + TRANSFER_SLOT*256 <= pc < BASE + (TRANSFER_SLOT+2)*256:
            for i, *_ in seq:
                sizes[i.address-BASE-TRANSFER_SLOT*256] = i.size | (128 if i.address == pc else 0)
    (folder / 'native_graph_image.hpp').write_text(
        'constexpr uint8_t image[] = {'+payload+'};\n'
        f'constexpr unsigned frame_slot = {FRAME_SLOT};\n'
        f'constexpr unsigned object_slot = {OBJECT_SLOT};\n'
        f'constexpr unsigned scalar_slot = {SCALAR_SLOT};\n'
        f'constexpr unsigned carry_slot = {CARRY_SLOT};\n'
        f'constexpr unsigned dispatch_slot = {len(PROGRAMS)};\n'
        f'constexpr unsigned transfer_slot = {TRANSFER_SLOT};\n'
        'constexpr uint8_t transfer_sites[] = {' + ','.join(map(str, sizes)) + '};\n')


if __name__ == '__main__':
    generate(Path(sys.argv[1]), sys.argv[2:] == ['1'])
