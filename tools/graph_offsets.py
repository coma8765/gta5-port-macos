"""Share one checked RSP range across compatible edges of an ARM graph.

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
    # Byte offset and width in the same checked allocation as slots.
    layout: dict[tuple[int, int], tuple[int, int]]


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
    if hits is None:
        hits = {}
    n = len(graph.nodes)
    changes, accesses, bounds = [], [], []
    for node in graph.nodes:
        delta, groups = _block(blocks[node.pc], fuse)
        changes.append(delta)
        accesses.append(groups)
        bounds.append((min(g[0] for g in groups), max(g[1] for g in groups))
                      if groups else None)

    # Weighted union with signed offsets. D[v] = RSP at v relative to
    # its component's arbitrary origin. No measured SP is ever assumed.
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

    ranges, slots, layout = {}, {}, {}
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
                layout[u, j] = offset, width
                slots[u, j] = (f'm.operand<false>(anchor + {literal(offset)}, '
                               f'proof, {offset}, {width}, true)')
    return Plan(ranges, carry, slots, layout)
