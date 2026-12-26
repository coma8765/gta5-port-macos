"""Fixed stack offsets in single-owner ARM graphs, independent of path counts.

An address fact is (entry register, signed displacement), or None if unknown.
Only the full checked host grant authorizes access. Values are never forwarded,
so writes through arbitrary aliases remain visible to later reads and RETs.
"""
from collections import deque

from fex_regions_aot import REG, X86_OP_IMM, X86_OP_REG, literal
from native_region import local, modified

_ENTRY = ((4, 0), (5, 0))


def _effect(i, body):
    """Describe RSP and RBP after a successful instruction in terms of its inputs."""
    writes = modified(i, body)
    # Treat partial writes and implicit clobbers conservatively even when
    # the lowering delegates the write to a helper.
    for r in i.regs_access()[1]:
        reg = REG.get(i.reg_name(r))
        if reg in (4, 5):
            writes |= 1 << reg
    out = [None if writes & (1 << r) else (r, 0) for r in (4, 5)]
    op, args = i.mnemonic, i.operands
    if op in ('push', 'call', 'pop', 'ret'):
        # The inventory rejects POP RSP, narrow pushes and RET imm16.
        # An indirect CALL [mem] still pushes, but cannot borrow a direct
        # operand because it also reads a distinct effective address.
        out[0] = (4, -8 if op in ('push', 'call') else 8)
    elif len(args) == 2 and args[0].type == X86_OP_REG and args[0].size == 8:
        dst = REG.get(i.reg_name(args[0].reg))
        if dst in (4, 5):
            if op in ('add', 'sub') and args[1].type == X86_OP_IMM:
                out[dst-4] = (dst, args[1].imm * (1 if op == 'add' else -1))
            elif op == 'mov' and args[1].type == X86_OP_REG and args[1].size == 8:
                src = REG.get(i.reg_name(args[1].reg))
                if src in (4, 5):
                    out[dst-4] = (src, 0)
    return tuple(out)


def _apply(state, effect):
    def step(expr):
        if expr is None:
            return None
        reg, delta = expr
        value = state[reg-4]
        return None if value is None else (value[0], value[1]+delta)
    return tuple(map(step, effect))


def _incoming(graph, effects):
    # Absence means unreachable. Each component can only lose its precise
    # value once. Seed *every* externally enterable root before backedges.
    incoming = dict.fromkeys(graph.roots, _ENTRY)
    todo = deque(incoming)
    while todo:
        index = todo.popleft()
        state = incoming[index]
        for effect in effects[index]:
            state = _apply(state, effect)
        for child in graph.nodes[index].successors:
            old = incoming.get(child)
            merged = state if old is None else tuple(
                x if x == y else None for x, y in zip(state, old))
            if merged != old:
                incoming[child] = merged
                todo.append(child)
    return incoming


def _compact(groups):
    # One span per entry register. Keep short adjacent groups even if a
    # distant displacement cannot share the same checked host allocation.
    best = []
    score = (0, 0)
    for start in {lo for lo, _, _ in groups}:
        chosen = [g for g in groups if start <= g[0] and g[1] <= start+1024]
        end = max(g[1] for g in chosen)  # fuse bounds each group to 256 bytes.
        rank = sum(len(g[2]) for g in chosen), start-end
        if rank > score:
            best, score = chosen, rank
    return best


def grants(graph, blocks, fuse):
    """Return graph-entry RW probes and direct operands by (node, instruction)."""
    seqs = [blocks[node.pc] for node in graph.nodes]
    effects = [[_effect(i, body) for i, body, _, _ in seq] for seq in seqs]
    accesses = {4: [], 5: []}
    for index, state in _incoming(graph, effects).items():
        before = []
        for effect in effects[index]:
            before.append(state)
            state = _apply(state, effect)
        for group in fuse(seqs[index], stack_singles=True):
            base = group['base']
            if base not in accesses:
                continue
            uses = []
            for j, disp, _, width in group['uses']:
                fact = before[j][base-4]
                if fact is None or (uses and fact[0] != reg):
                    break
                reg, delta = fact
                uses.append(((index, j), delta+disp, width))
            else:
                lo = min(d for _, d, _ in uses)
                hi = max(d+w for _, d, w in uses)
                if hi-lo <= 1024:
                    accesses[reg].append((lo, hi, uses))
    probes, slots = [], {}
    for reg, groups in accesses.items():
        chosen = _compact(groups)
        if sum(len(g[2]) for g in chosen) < 2:
            continue
        lo = min(g[0] for g in chosen)
        width = max(g[1] for g in chosen) - lo
        name = f'proof{reg}'
        probes.append((name, f'm.stack_ram<true, {int(reg==5)}>(m.r[{reg}] + {literal(lo)}, {width})'))
        for _, _, uses in chosen:
            for key, d, w in uses:
                slots[key] = f'm.operand<false>(entry{reg} + {literal(d)}, {name}, {d-lo}, {w}, true)'
    return probes, slots


def bind_node(index, seq, slots, bind, fuse):
    """Use graph-local registers for every remaining guard, including singletons."""
    guards, operands = bind(seq, 'false')
    for group in fuse(seq, stack_singles=True):
        uses = [j for j, *_ in group['uses']]
        if all((index, j) in slots for j in uses):
            del guards[uses[0]]
            for j in uses:
                operands[j] = slots[index, j]
    return ({j: (name, local(expr)) for j, (name, expr) in guards.items()},
            {j: local(expr) for j, expr in operands.items()})
