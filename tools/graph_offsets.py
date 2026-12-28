"""Share checked stack and optional frame ranges across compatible ARM graph edges.

The graph supplies legal edges. Their profile weights affect only which
inconsistent stack adjustments require a fresh proof. Never cache values
or propagate a pointer across a dispatch, side exit or service boundary.
"""
from collections import deque
from dataclasses import dataclass

from fex_regions_aot import REG, literal
from native_region import modified
from graph_grants import _ENTRY, _apply, _compact, _effect


@dataclass
class Plan:
    ranges: dict[int, tuple[int, int]]
    carry: set[tuple[int, int]]
    slots: dict[tuple[int, int], str]


def _data_groups(seq, fuse):
    before, last = [], [-1] * 16
    for j, (i, body, *_) in enumerate(seq):
        before.append(tuple(last))
        writes = modified(i, body)
        for r in i.regs_access()[1]:
            reg = REG.get(i.reg_name(r))
            if reg is not None:
                writes |= 1 << reg
        for reg in range(16):
            if writes & (1 << reg):
                last[reg] = j
    candidates = {}
    for g in fuse(seq, data_singles=True):
        reg = g['base']
        definition = before[g['uses'][0][0]][reg]
        if reg in (4, 5) or before[g['uses'][-1][0]][reg] != definition:
            continue
        uses = [(j, d, w, g['write']) for j, d, _, w in g['uses']]
        candidates.setdefault((reg, definition), []).append((g['start'], g['end'], uses))

    return candidates, last


def data_spans(seq, fuse):
    """Return first-use probes and direct operands for stable data bases.

    A read of a base can split ordinary fusion without changing the pointer.
    Merge only complete groups. No proof is live on any incoming edge, even
    a backedge. An instruction can overwrite its own base after its last use.
    """
    candidates, _ = _data_groups(seq, fuse)
    return _local_spans(candidates)


def _local_spans(candidates):
    # Clone at most one suffix per node. All selected bases must already
    # have their final value when that suffix begins.
    groups = [(reg, definition, _compact(items))
              for (reg, definition), items in candidates.items()]
    viable = [(reg, d, gs) for reg, d, gs in groups if sum(len(g[2]) for g in gs) >= 2]
    if not viable:
        return [], {}
    first = min(gs[0][2][0][0] for _, _, gs in viable)
    probes, slots = [], {}
    for reg, definition, chosen in viable:
        if definition >= first:
            continue
        uses = [use for _, _, items in chosen for use in items]
        lo, hi = min(g[0] for g in chosen), max(g[1] for g in chosen)
        write = int(any(store for _, _, _, store in uses))
        name = f'data{reg}'
        args = f'regs[{reg}], {lo}LL, {hi-lo}'
        probes.append((name, f'm.proven_ram<{write}>({args})'))
        for j, disp, width, _ in uses:
            if not 0 < width <= hi-lo or not lo <= disp <= hi-width:
                raise ValueError('invalid graph data offset')
            addr = f'regs[{reg}] + {literal(disp)}'
            slots[j] = f'm.operand<false, true>({addr}, {name}, {disp-lo}, {width}, {write})'
    return probes, slots


def object_inventory(graphs, blocks, fuse):
    """Count potential reuse before applying span, permission or stack limits.

    This is a may analysis, never a grant. Any predecessor can make a
    target interesting, even when another path or external entry cannot.
    """
    definitions = incoming = reusable = 0
    for graph in graphs:
        facts = [_data_groups(blocks[node.pc], fuse) for node in graph.nodes]
        seen = set()
        todo = []
        for k, (groups, last) in enumerate(facts):
            definitions += len(groups)
            for reg, definition in groups:
                incoming += definition == -1
                if definition == last[reg]:
                    todo.extend((v, reg) for v in graph.nodes[k].successors)
        while todo:
            k, reg = todo.pop()
            if (k, reg) in seen:
                continue
            seen.add((k, reg))
            groups, last = facts[k]
            reusable += (reg, -1) in groups
            if last[reg] == -1:
                todo.extend((v, reg) for v in graph.nodes[k].successors)
    return dict(definitions=definitions, incoming=incoming, reusable=reusable)


def object_spans(graph, blocks, fuse, hits, stack):
    """One live host pointer per specialized label. No root inherits it.

    Each node must actually read the incoming register before any write.
    A final load can replace the register, but then no outgoing edge can
    carry its proof. Keep the original local paths for every other entry.
    """
    uses, unchanged = {}, set()
    for k, node in enumerate(graph.nodes):
        seq = blocks[node.pc]
        groups, last = _data_groups(seq, fuse)
        _, local = _local_spans(groups)
        for (reg, definition), items in groups.items():
            if definition != -1:
                continue
            chosen = [use for _, _, group in _compact(items) for use in group]
            # Never lose a profitable local span for an unrelated base.
            if local.keys() - {j for j, *_ in chosen}:
                continue
            uses[k, reg] = chosen
            if last[reg] == -1:
                unchanged.add((k, reg))

    # Grow disjoint components in training order. Only compatible edges
    # enter a specialized label. A stack refresh goes to the ordinary label.
    edges = [(u, v, r) for u, r in sorted(unchanged) for v in graph.nodes[u].successors
             if (v, r) in uses and (v not in stack.ranges or (u, v) in stack.carry)]
    groups, base = {}, {}
    def weight(edge):
        u, v, _ = edge
        return hits.get((graph.nodes[u].pc, graph.nodes[v].pc), 0)

    for u, v, r in sorted(edges, key=weight, reverse=True):
        nodes = groups.get(u, {u}) | groups.get(v, {v})
        if base.get(u, r) != r or base.get(v, r) != r:
            continue
        bounds = [(d, d+w) for k in nodes for _, d, w, _ in uses[k, r]]
        if max(hi for _, hi in bounds) - min(lo for lo, _ in bounds) > 1024:
            continue
        for k in nodes:
            groups[k] = nodes
            base[k] = r

    carry = {(u, v) for u, v, r in edges if u in groups and groups[u] == groups.get(v) and base[u] == r}
    probes, slots = {}, {}
    for k, nodes in groups.items():
        r = base[k]
        all_uses = [use for n in nodes for use in uses[n, r]]
        lo = min(d for _, d, _, _ in all_uses)
        hi = max(d+w for _, d, w, _ in all_uses)
        write = int(any(store for _, _, _, store in all_uses))
        if any(u == k for u, _ in carry):
            probes[k] = f'm.proven_ram<{write}>(regs[{r}], {lo}LL, {hi-lo})'
        slots[k] = {j: f'm.operand<false, true>(regs[{r}] + {literal(d)}, object, {d-lo}, {w}, {write})'
                    for j, d, w, _ in uses[k, r]}
    return probes, carry, slots


def _block(seq, fuse, root=4):
    # Partition by provenance. RBP operands already derived from this
    # block's incoming RSP belong exclusively to the original RSP proof.
    state = _ENTRY
    before = []
    for i, body, _, _ in seq:
        before.append(state)
        state = _apply(state, _effect(i, body))
    end = state[root-4]
    delta = end[1] if end and end[0] == root else None
    groups = []
    for group in fuse(seq, stack_singles=True):
        base = group['base']
        if base not in (4, 5) or (root == 5 and base != 5):
            continue
        # Keep the block's normal fused guard intact unless every access
        # in the group can use this one contiguous host allocation.
        uses = []
        for j, disp, _, width in group['uses']:
            fact = before[j][base-4]
            if fact is None or fact[0] != root:
                break
            uses.append((j, fact[1]+disp, width))
        else:
            lo = min(d for _, d, _ in uses)
            hi = max(d+w for _, d, w in uses)
            if hi-lo <= 1024:
                groups.append((lo, hi, uses))
    return delta, _compact(groups)


def plan(graph, blocks, fuse, hits=None, *, frame=False):
    """Return entry-relative ranges, proof-preserving edges and direct slots.

    On an external entry or non-carry edge to v in ranges, the caller must
    prove [anchor, anchor+width) for RW using the live RSP (RBP for a
    frame) plus ranges[v][0] modulo 2**64. Failure resumes ordinary
    checked code at v before entry.
    """
    if hits is None:
        hits = {}
    n = len(graph.nodes)
    changes, accesses, bounds = [], [], []
    for node in graph.nodes:
        delta, groups = _block(blocks[node.pc], fuse, 5 if frame else 4)
        changes.append(delta)
        accesses.append(groups)
        bounds.append((min(g[0] for g in groups), max(g[1] for g in groups))
                      if groups else None)

    # Weighted union with signed offsets. D[v] is the entry register at v
    # relative to its component's arbitrary origin. Never assume its value.
    parent = list(range(n))
    distance = [0]*n

    def find(u):
        if parent[u] != u:
            root, shift = find(parent[u])
            parent[u] = root
            distance[u] += shift
        return parent[u], distance[u]

    edges = [(u, v) for u, node in enumerate(graph.nodes)
             if changes[u] is not None for v in node.successors]

    def weight(edge):
        u, v = edge
        return hits.get((graph.nodes[u].pc, graph.nodes[v].pc), 0)

    for u, v in sorted(edges, key=weight, reverse=True):
        a, x = find(u)
        b, y = find(v)
        if a == b:
            continue
        shift = x + changes[u] - y
        span = bounds[a]
        if bounds[b]:
            lo, hi = bounds[b]
            lo, hi = lo+shift, hi+shift
            if span:
                lo, hi = min(lo, span[0]), max(hi, span[1])
            if hi-lo > 1024:
                continue
            span = lo, hi
        parent[b], distance[b], bounds[a] = a, shift, span

    # Cycles can contain conflicting deltas. Membership alone is never
    # sufficient. Verify each edge equation against the final offsets.
    incoming = [[] for _ in graph.nodes]
    for u, v in edges:
        a, x = find(u)
        b, y = find(v)
        if a == b and x + changes[u] == y:
            incoming[v].append(u)

    # Skip speculative probes where no use is reachable without a rebase.
    live = {u for u, groups in enumerate(accesses) if groups}
    todo = deque(live)
    carry = set()
    while todo:
        v = todo.popleft()
        for u in incoming[v]:
            carry.add((u, v))
            if u not in live:
                live.add(u)
                todo.append(u)

    prefix = 'frame_' if frame else ''
    ranges, slots = {}, {}
    for u in sorted(live):
        root, shift = find(u)
        lo, hi = bounds[root]
        low = lo - shift
        ranges[u] = low, hi-lo
        for _, _, uses in accesses[u]:
            for j, disp, width in uses:
                offset = disp - low
                if not 0 < width <= hi-lo or not 0 <= offset <= hi-lo-width:
                    raise ValueError('invalid graph stack offset')
                slots[u, j] = (f'm.operand<false>({prefix}anchor + {literal(offset)}, '
                               f'{prefix}proof, {offset}, {width}, true)')
    return Plan(ranges, carry, slots)


def from_stack(graph, blocks, stack, frame):
    """Find frame refreshes proved by the predecessor's live stack range.

    A prologue can set RBP from RSP and then shift or replace RSP. Use
    the source anchor before any target rebase. A POP or aliased memory
    load never establishes this relation, even on a predicted return.
    """
    direct = {}
    for u, node in enumerate(graph.nodes):
        if u not in stack.ranges:
            continue
        state = _ENTRY
        for i, body, *_ in blocks[node.pc]:
            state = _apply(state, _effect(i, body))
        bp = state[1]
        if not bp or bp[0] != 4:
            continue
        start, size = stack.ranges[u]
        for v in node.successors:
            if v not in frame.ranges or (u, v) in frame.carry:
                continue
            low, width = frame.ranges[v]
            offset = bp[1] + low - start
            if 0 <= offset <= size - width:
                direct[u, v] = offset
    return direct


@dataclass
class Loop:
    node: int
    index: int
    bound: int
    step: int
    accesses: dict
    stack_size: int

    def operands(self):
        result = {}
        for j, (base, index, scale, width, write, _) in self.accesses.items():
            addr = f'regs[{base}] + regs[{index}] * {scale}'
            delta = f'(regs[{index}] - loop_low) * {scale}'
            result[j] = f'm.loop_operand({addr}, span{j}, {delta}, {width}, {int(write)})'
        return result

    def admission(self):
        # Re-entering any root starts empty. Even an external body entry
        # must independently prove the induction domain before borrowing.
        yield f'  if (loop_left) {{ --loop_left; goto D{self.node}; }}'
        yield '  if (loop_enabled) {'
        yield f'    const auto start = Machine::loop_value<uint32_t>(proof + {self.index});'
        yield f'    if (start < {self.bound}u) {{'
        steps = f'({self.bound-1}u - start)' if self.step > 0 else 'start'
        yield f'      const auto n = std::min(65535u, {steps} / {abs(self.step)}u);'
        yield f'      const auto distance = n * {abs(self.step)}u;'
        yield '      loop_low = start' + (' - distance;' if self.step < 0 else ';')
        for j, (_, _, scale, width, write, expr) in self.accesses.items():
            yield (f'      span{j} = m.loop_ram<{int(write)}>({expr}, loop_low * {scale}ULL, '
                   f'distance * {scale}ULL + {width}, anchor, {self.stack_size});')
        ready = ' && '.join(f'span{j}' for j in self.accesses)
        yield f'      if ({ready}) {{ loop_left = n; goto D{self.node}; }}'
        yield '    }'
        yield '    loop_enabled = false;'
        yield '  }'


def indexed_loop(graph, blocks, stack):
    """One simple cycle, with all indexed operands in one block.

    Follow actual definitions of a stack-spilled induction variable.
    No register fact survives a node boundary. Exactly one counter store
    per cycle, after every indexed use, and no other writes to the stack.
    """
    from fex_regions_aot import X86_OP_IMM, X86_OP_MEM, X86_OP_REG, LIMIT
    nodes = graph.nodes
    if any(len(n.successors) != 1 for n in nodes):
        return None
    seen, k = set(), 0
    while k not in seen:
        seen.add(k)
        k = nodes[k].successors[0]
    if k or len(seen) != len(nodes):
        return None

    counter = update = body_node = guard = None
    accesses, pointers = {}, []
    for k, node in enumerate(nodes):
        seq = blocks[node.pc]
        facts = {}
        for j, (i, body, *_) in enumerate(seq):
            op, args = i.mnemonic, i.operands
            writes = modified(i, body)
            for r in i.regs_access()[1]:
                reg = REG.get(i.reg_name(r))
                if reg is not None:
                    writes |= 1 << reg
            if writes & (1 << 4) or op in ('call', 'ret', 'push', 'pop'):
                return None
            dst = REG.get(i.reg_name(args[0].reg)) if args and args[0].type == X86_OP_REG else None
            src = next((a for a in args if a.type == X86_OP_MEM), None)
            fact = None
            if src is not None:
                x = src.mem
                if i.addr_size != 8 or x.segment:
                    return None
                base = i.reg_name(x.base)
                store = args[0].type == X86_OP_MEM
                if op == 'lea':
                    if base != 'rip' or x.index or args[0].size != 8:
                        return None
                    addr = i.address + i.size + x.disp
                    if not 0 <= addr < LIMIT:
                        return None
                    fact = 'constant', addr
                elif base == 'rsp' and not x.index and (k, j) in stack.slots:
                    if store:
                        if (update or op != 'mov' or src.size != 4 or args[1].type != X86_OP_REG):
                            return None
                        step = facts.get(REG.get(i.reg_name(args[1].reg)))
                        if not step or step[0] != 'step' or step[1] != x.disp:
                            return None
                        update = k, j, step[2], x.disp
                    elif op in ('mov', 'movsxd') and src.size in (4, 8):
                        fact = ('pointer' if src.size == 8 else 'index'), x.disp
                    else:
                        return None
                elif x.index and not x.disp and op in ('mov', 'movzx', 'movsxd'):
                    if body_node not in (None, k) or k not in stack.ranges or len(accesses) >= 4:
                        return None
                    b, r = REG.get(base), REG.get(i.reg_name(x.index))
                    origin, induction = facts.get(b), facts.get(r)
                    if not origin or not induction or induction[0] != 'index':
                        return None
                    if counter not in (None, induction[1]):
                        return None
                    counter, body_node = induction[1], k
                    low, size = stack.ranges[k]
                    if origin[0] == 'constant':
                        expr = literal(origin[1])
                    elif origin[0] == 'pointer' and low <= origin[1] <= low + size - 8:
                        pointers.append(origin[1])
                        expr = f'Machine::loop_value<uint64_t>(proof + {origin[1]-low})'
                    else:
                        return None
                    accesses[j] = b, r, x.scale, src.size, store, expr
                else:
                    return None
            elif len(args) == 2 and args[1].type == X86_OP_IMM and dst in facts:
                old = facts[dst]
                if old[0] == 'index':
                    value = args[1].imm
                    if op in ('add', 'sub') and args[0].size == 4 and 0 < abs(value) <= 4096:
                        fact = 'step', old[1], value if op == 'add' else -value
                    if (op == 'cmp' and 0 < value < 2**31 and j == len(seq)-2 and
                            seq[-1][0].mnemonic == 'jae' and seq[-1][2][1] == nodes[node.successors[0]].pc):
                        guard = old[1], value
            for reg in list(facts):
                if writes & (1 << reg):
                    del facts[reg]
            if fact and dst is not None:
                facts[dst] = fact
    if not accesses or not guard or not update or guard[0] != counter or update[3] != counter:
        return None
    if update[0] == body_node and update[1] <= max(accesses):
        return None
    low, size = stack.ranges[body_node]
    if not low <= counter <= low + size - 4 or any(p < counter+4 and p+8 > counter for p in pointers):
        return None
    return Loop(body_node, counter-low, guard[1], update[2], accesses, size)
