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
