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


def data_spans(seq, fuse):
    """Return first-use probes and direct operands for stable data bases.

    A read of a base can split ordinary fusion without changing the pointer.
    Merge only complete groups. No proof is live on any incoming edge, even
    a backedge. An instruction can overwrite its own base after its last use.
    """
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


def _frame_edges(graph, blocks, stack, frame):
    """Find frame refreshes proved by the predecessor's live stack range.

    A prologue can set RBP from RSP and then shift or replace RSP. Use
    the source anchor before any target rebase. A POP or aliased memory
    load never establishes this relation, even on a predicted return.
    """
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
            yield (u, v), offset, width, size


def from_stack(graph, blocks, stack, frame):
    return {edge: offset for edge, offset, width, size in _frame_edges(graph, blocks, stack, frame)
            if 0 <= offset <= size - width}


def frame_prefixes(graph, blocks, stack, frame):
    """Extend a stack grant downward for frames derived from its RSP.

    All predecessors carrying the grant must cover the same prefix. A
    restored BP or a target above the upper bound still needs a fresh check.
    """
    incoming = [[] for _ in graph.nodes]
    for u, v in stack.carry:
        incoming[v].append(u)
    prefixes, edges = {}, {}
    for (u, v), offset, width, size in _frame_edges(graph, blocks, stack, frame):
        extra = -offset
        if 0 < extra <= 1024 - size and width <= size + extra:
            edges[u, v] = extra
            prefixes[u] = max(prefixes.get(u, 0), extra)
    pending = deque(prefixes)
    while pending:
        v = pending.popleft()
        for u in incoming[v]:
            if prefixes.get(u, 0) < prefixes[v]:
                prefixes[u] = prefixes[v]
                pending.append(u)
    return prefixes, edges
