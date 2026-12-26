"""Share checked RSP and RBP ranges across compatible edges of an ARM graph.

The graph supplies legal edges. Their profile weights affect only which
inconsistent stack adjustments require a fresh proof. Never cache values
or propagate a pointer across a dispatch, side exit or service boundary.
"""
from collections import deque
from dataclasses import dataclass

from fex_regions_aot import literal
from graph_grants import _ENTRY, _apply, _compact, _effect


@dataclass
class Plan:
    ranges: dict[int, tuple[int, int]]
    carry: set[tuple[int, int]]
    slots: dict[tuple[int, int], str]


def _block(seq, fuse):
    # Every block starts at its own current RSP. RBP qualifies only when
    # derived from that RSP within this block, never from a previous entry.
    state = _ENTRY
    before = []
    for i, body, _, _ in seq:
        before.append(state)
        state = _apply(state, _effect(i, body))
    sp = state[0]
    delta = sp[1] if sp and sp[0] == 4 else None
    groups = []
    for group in fuse(seq, stack_singles=True):
        base = group['base']
        if base not in (4, 5):
            continue
        # Keep the block's normal fused guard intact unless every access
        # in the group can use this one contiguous host allocation.
        uses = []
        for j, disp, _, width in group['uses']:
            fact = before[j][base-4]
            if fact is None or fact[0] != 4:
                break
            uses.append((j, fact[1]+disp, width))
        else:
            lo = min(d for _, d, _ in uses)
            hi = max(d+w for _, d, w in uses)
            if hi-lo <= 1024:
                groups.append((lo, hi, uses))
    return delta, _compact(groups)


def plan(graph, blocks, fuse, hits=None):
    """Return entry-relative ranges, proof-preserving edges and direct slots.

    On an external entry or non-carry edge to v in ranges, the caller must
    check [anchor, anchor+width) for RW, anchor = live RSP + ranges[v][0]
    modulo 2**64. Failure resumes ordinary checked code at v before entry.
    """
    return _plan(graph, blocks, fuse, hits, bp=False)


def _bp_block(seq, fuse):
    # Keep only complete RBP groups before the first clobber, including
    # partial and implicit writes. A later RSP-derived group belongs to SP.
    stop = next((j for j, (i, body, _, _) in enumerate(seq)
                 if _effect(i, body)[1] != (5, 0)), len(seq))
    groups = [(g['start'], g['end'], [(j, d, w) for j, d, _, w in g['uses']])
              for g in fuse(seq, stack_singles=True)
              if g['base'] == 5 and g['uses'][-1][0] < stop]
    return (0 if stop == len(seq) else None), _compact(groups)


def plan_bp(graph, blocks, fuse, hits=None):
    """An independent span relative to live RBP, carried only if unchanged."""
    return _plan(graph, blocks, fuse, hits, bp=True)


def _plan(graph, blocks, fuse, hits, *, bp):
    if hits is None:
        hits = {}
    n = len(graph.nodes)
    changes, accesses, bounds = [], [], []
    analyze = _bp_block if bp else _block
    for node in graph.nodes:
        delta, groups = analyze(blocks[node.pc], fuse)
        changes.append(delta)
        accesses.append(groups)
        bounds.append((min(g[0] for g in groups), max(g[1] for g in groups))
                      if groups else None)

    # Weighted union with signed offsets. RBP edges always have delta 0.
    # No measured register value is ever assumed.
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

    if bp:
        # Start the second proof only at a use that can eliminate at least
        # two guards, including a repeated group on a cycle. Keep transit
        # nodes between uses, without pulling probes up to unrelated roots.
        live = {u for u in live if len(accesses[u]) >= 2 or
                (accesses[u] and any((u, v) in carry for v in graph.nodes[u].successors))}
        todo = deque(live)
        while todo:
            u = todo.popleft()
            for v in graph.nodes[u].successors:
                if (u, v) in carry and v not in live:
                    live.add(v)
                    todo.append(v)
        carry = {(u, v) for u, v in carry if u in live}

    ranges, slots = {}, {}
    prefix = 'bp_' if bp else ''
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
