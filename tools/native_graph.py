"""Offline selection of bounded, disjoint control-flow graphs.

A trace contains entries, not retirements. It ranks edges already permitted
by the decoded inventory. A RET shortcut still requires a checked read of
the actual return slot and comparison with its validated continuation.
"""
from bisect import bisect_right
from collections import Counter, defaultdict
from dataclasses import dataclass
from heapq import heapify, heappop, heappush, nlargest

from fex_regions_aot import COND, LIMIT, REG, RETURNS, TRANSFERS, X86_OP_IMM
from native_strings import REPEATED

MAX_NODES = 64
MAX_GRAPHS = 768 // MAX_NODES
MAX_CANDIDATES = 4 * MAX_GRAPHS
MAX_ROOTS = 8
MAX_RETURNS = 4


@dataclass(frozen=True)
class Block:
    pc: int
    steps: int
    size: int
    kind: str
    successors: tuple[int, ...]  # Indices within Graph.nodes.


@dataclass(frozen=True)
class Graph:
    roots: tuple[int, ...]  # Indices within nodes, just like successors.
    nodes: tuple[Block, ...]


def distances(graph):
    """Shortest prior charges and block visits at each validated graph label.

    These are independent minima over all legal edges, including cold returns.
    Unknown charge bounds or unreachable nodes retain ordinary accounting.
    """
    if any(type(n.steps) is not int or not 1 <= n.steps <= 64 for n in graph.nodes):
        return None

    def shortest(cost):
        work = [(0, k) for k in graph.roots]
        heapify(work)
        result = [None] * len(graph.nodes)
        while work:
            before, u = heappop(work)
            if result[u] is not None:
                continue
            result[u] = before
            for v in graph.nodes[u].successors:
                heappush(work, (before + cost(graph.nodes[u]), v))
        return result

    steps = shortest(lambda node: node.steps)
    if None in steps:
        return None
    return tuple(zip(steps, shortest(lambda node: 1)))


def _edges(seq, continuations):
    """Cross-check the lowered terminator against its decoded operands."""
    i, _, out, cc = seq[-1]
    op, end = i.mnemonic, i.address + i.size
    if op in RETURNS and not out and cc is None:
        return 'ret', continuations.get(i.address, ())
    if op in REPEATED and not out and cc is None and i.bytes == REPEATED[op]:
        # Each iteration exits to a fresh budget/permission check at RIP.
        return 'indirect', ()
    if op in ('jmp', 'call') or op in COND:
        if len(i.operands) == 1:
            arg = i.operands[0]
            if arg.type != X86_OP_IMM:
                if not out and cc is None and op in ('jmp', 'call'):
                    return 'indirect', ()
            elif op in COND:
                if cc == COND.index(op) and out == [arg.imm, end]:
                    return 'branch', out
            elif cc is None and out == ([arg.imm, end] if op == 'call' else [arg.imm]):
                # The second CALL edge is a continuation, not an immediate jump.
                return ('call' if op == 'call' else 'direct'), out[:1]
    elif op not in RETURNS and cc is None and out == [end]:
        return 'direct', out
    raise ValueError('inconsistent graph terminator')


def _partition(edges, *, entry=None, limit=MAX_GRAPHS, structural=None):
    # Merge the highest-weight neighboring pair. PC order breaks every tie.
    adj = defaultdict(Counter)
    for (u, v), weight in edges.items():
        if u != v:
            adj[u][v] += weight
            adj[v][u] += weight
    groups = {u: {u} for u in adj}
    if entry is not None:
        # A verified self-loop can form a complete static graph on its own.
        for u, v in edges:
            if u == v and u not in groups:
                groups[u] = {u}
    heap = [(-w, u, v) for u in adj for v, w in adj[u].items() if u < v]
    heapify(heap)
    while heap:
        neg, u, v = heappop(heap)
        if u not in groups or v not in groups or adj[u][v] != -neg:
            continue
        if len(groups[u]) + len(groups[v]) > MAX_NODES:
            continue
        groups[u].update(groups.pop(v))
        del adj[u][v]
        for z, weight in adj.pop(v).items():
            if z == u:
                continue
            del adj[z][v]
            adj[u][z] += weight
            adj[z][u] += weight
            heappush(heap, (-adj[u][z], min(u, z), max(u, z)))
    owner = {u: key for key, group in groups.items() for u in group}
    gain = Counter()
    for (u, v), weight in edges.items():
        if u in owner and owner[u] == owner.get(v):
            gain[owner[u]] += weight
    order = sorted(gain, key=lambda k: (entry not in groups[k], -gain[k], k))
    if structural is not None and len(order) > limit:
        # Reserve one output budget for dense loops before connectivity
        # cuts the pool. A connected n-node group needs >= n edges to cycle.
        def recurring():
            for k in order:
                if gain[k] >= len(groups[k]):
                    cyclic, back = _cycles(_targets(groups[k], structural, edges))
                    if back:
                        yield (len(cyclic) + back) / len(groups[k]), gain[k], -k

        reserved = {-key for _, _, key in nlargest(MAX_GRAPHS, recurring())}
        order.sort(key=lambda k: (entry not in groups[k], k not in reserved))
    return [groups[k] for k in order if entry is not None or len(groups[k]) >= 2][:limit]


def _targets(group, legal, edges):
    targets = {}
    for u in group:
        kind, permitted = legal[u]
        choices = {v for v in permitted if v in group and (u, v) in edges}
        if kind == 'ret':
            choices = sorted(choices, key=lambda v: (-edges[u, v], v))[:MAX_RETURNS]
        targets[u] = sorted(choices)
    return targets


def _cycles(targets):
    """Find cyclic components and DFS back edges within one bounded group."""
    parents = {u: [] for u in targets}
    for u, dests in targets.items():
        for v in dests:
            parents[v].append(u)
    active, finished, order = set(), set(), []
    back = 0
    for start in sorted(targets):
        todo = [(start, False)]
        while todo:
            u, done = todo.pop()
            if done:
                active.remove(u)
                finished.add(u)
                order.append(u)
            elif u in active:
                back += 1
            elif u not in finished:
                active.add(u)
                todo.append((u, True))
                todo.extend((v, False) for v in targets[u])
    cyclic = set()
    for u in reversed(order):
        if u not in finished:
            continue
        component = [u]
        finished.remove(u)
        for v in component:
            for parent in parents[v]:
                if parent in finished:
                    finished.remove(parent)
                    component.append(parent)
        if len(component) > 1 or u in targets[u]:
            cyclic.update(component)
    return cyclic, back


def _size(pc, seq, starts, spans):
    index = bisect_right(starts, pc) - 1
    if index < 0 or not 0 < pc < LIMIT:
        raise ValueError('unvalidated graph entry')
    base, data = spans[index]
    end = pc
    for j, (i, _, out, cc) in enumerate(seq):
        offset = end - base
        if (i.address != end or i.size <= 0 or end+i.size > LIMIT or
                data[offset:offset+i.size] != i.bytes):
            raise ValueError('unvalidated graph bytes')
        end += i.size
        if j+1 < len(seq) and (cc is not None or out != [end] or
                              i.mnemonic in TRANSFERS or i.mnemonic in COND):
            raise ValueError('interior graph terminator')
    return end - pc


def select(blocks, spans, words, continuations, *, weights=None):
    """Consume native_region.trace_words. Zero and unknown PCs cut edges."""
    legal = {pc: _edges(seq, continuations) for pc, seq in blocks.items()}
    visits, hits = Counter(), Counter()
    prev = None
    for pc in words:
        if not pc or pc not in legal:
            prev = None
            continue
        visits[pc] += 1
        if prev is not None and pc in legal[prev][1]:
            hits[prev, pc] += 1
        prev = pc
    hot = {edge: n for edge, n in hits.items() if n >= 2}
    if weights is not None:
        weights.update(hot)
    return _graphs(blocks, spans, legal, hot, visits=visits)


def select_static(blocks, spans, continuations, entry, *, policy='baseline'):
    """Partition verified adjacencies without collecting or inventing visits."""
    if type(entry) is not int or not 0 < entry < LIMIT:
        raise ValueError('invalid static graph entry')
    if policy not in ('baseline', 'pruned', 'structural'):
        raise ValueError('invalid static graph policy')
    legal = {pc: _edges(seq, continuations) for pc, seq in blocks.items()}
    # Each distinct legal adjacency contributes one unit of connectivity.
    edges = {(u, v): 1 for u, (_, targets) in legal.items() for v in targets if v in blocks}
    graphs = _graphs(blocks, spans, legal, edges, entry=entry, policy=policy)
    if policy == 'baseline':
        return graphs

    starts = [pc for pc, _ in spans]
    for graph in graphs:
        validate(graph, blocks, spans, starts, continuations)
    return graphs


def _reachable(roots, targets):
    live, todo = set(roots), list(roots)
    while todo:
        for v in targets[todo.pop()]:
            if v not in live:
                live.add(v)
                todo.append(v)
    return live


def _static_roots(candidates, targets, entry, cyclic=frozenset()):
    # A closed cycle may have no ingress, or only external exits.
    if not any(targets[u] for u in candidates):
        candidates.add(min(u for u in targets if targets[u]))
    if len(candidates) <= MAX_ROOTS:
        return candidates

    # Count outgoing edges once per reachable source, after bounding RETs.
    reach = {u: _reachable([u], targets) for u in candidates}
    roots, live = [], set()
    while len(roots) < MAX_ROOTS:
        def rank(u):
            gain = sum(len(targets[v]) + 2 * (v in cyclic) for v in reach[u] - live)
            return u != entry, -gain, u
        root = min(reach, key=rank)
        live.update(reach.pop(root))
        roots.append(root)
    return roots


def _registers(seq):
    """Approximate incoming uses and definitions for ranking only."""
    uses, defs = set(), set()
    for i, *_ in seq:
        reads, writes = i.regs_access()
        uses.update({REG.get(i.reg_name(r)) for r in reads} - defs)
        defs.update(REG.get(i.reg_name(r)) for r in writes)
    return uses - {None}, defs - {None}


def _profit(graph, blocks, legal, calls):
    # Only surviving edges can keep register state local. A changed RSP
    # or RBP consumed by the next block may require a fresh range proof.
    targets = {u: node.successors for u, node in enumerate(graph.nodes)}
    cyclic, back = _cycles(targets)
    state = [_registers(blocks[n.pc]) for n in graph.nodes]
    reuse = refresh = repeated = exits = transfers = 0
    for u, node in enumerate(graph.nodes):
        if node.kind in ('ret', 'indirect'):
            exits += 1  # Unmatched return or dynamic lookup.
        else:
            exits += len(set(legal[node.pc][1])) - len(node.successors)
        for v in node.successors:
            transfers += 1
            repeated += node.kind == 'call' and calls[graph.nodes[v].pc] > 1
            carried = state[u][1] & state[v][0]
            reuse += bool(carried - {4, 5})
            refresh += bool(carried & {4, 5})

    # Relative priorities, never visit counts. Charge for duplicated
    # ordinary bodies, wrapper entries and instruction emission.
    cost = len(graph.nodes) + len(graph.roots) + sum(n.steps for n in graph.nodes) // 8
    return (4 * transfers + 8 * len(cyclic) + 16 * back + 2 * (repeated + reuse)
            - exits - refresh - cost)


def _graphs(blocks, spans, legal, edges, *, visits=None, entry=None, policy='baseline'):
    starts = [pc for pc, _ in spans]
    structural = policy == 'structural'
    groups = _partition(edges, entry=entry, structural=legal if structural else None,
                        limit=MAX_GRAPHS if policy == 'baseline' else MAX_CANDIDATES)
    if visits is None:
        owner = {u: k for k, group in enumerate(groups) for u in group}
        external = {entry} | {v for u, v in edges if owner.get(u) != owner.get(v)}
        if structural:
            calls = Counter(v for u, v in edges if v in owner and legal[u][0] == 'call')
    graphs = []
    ranked = []
    for group in groups:
        targets = _targets(group, legal, edges)
        if visits is None:
            # Preserve external ingress and starts after a checked gap.
            interior = {v for dests in targets.values() for v in dests}
            candidates = (group - interior) | (group & external)
            cyclic = _cycles(targets)[0] if structural else ()
            roots = _static_roots(candidates, targets, entry, cyclic)
        else:
            # All remaining visits entered from outside the retained edges.
            incoming = {u: visits[u] for u in group}
            for u in group:
                for v in targets[u]:
                    incoming[v] -= edges[u, v]
            roots = sorted(group, key=lambda u: (-incoming[u], -visits[u], u))[:MAX_ROOTS]
        live = _reachable(roots, targets)
        if policy != 'baseline' and len(roots) < MAX_ROOTS:
            # Cross-group ingress stays external even if a group is discarded.
            # Revisit only incoming edges from pruned sources and cut RETs.
            # Keep existing roots so no reachable path can disappear.
            extra = {v for u in group for v in legal[u][1]
                     if v in live and (u not in live or v not in targets[u])}
            roots = set(roots)
            roots.update(sorted(extra - roots)[:MAX_ROOTS-len(roots)])
        labels = {u: j for j, u in enumerate(sorted(live))}
        nodes = tuple(Block(u, len(blocks[u]), _size(u, blocks[u], starts, spans),
                            legal[u][0], tuple(labels[v] for v in targets[u]))
                      for u in labels)
        graph = Graph(tuple(sorted(labels[u] for u in roots)), nodes)
        if policy == 'baseline':
            graphs.append(graph)
        else:
            score = (_profit(graph, blocks, legal, calls) if structural
                     else sum(len(n.successors) for n in nodes))
            if entry in live or score > 0:
                ranked.append((entry not in live, -score, nodes[0].pc, graph))
    if policy == 'baseline':
        return graphs
    return [row[-1] for row in sorted(ranked)[:MAX_GRAPHS]]


def validate(graph, blocks, spans, starts, continuations):
    """Recheck plans at emission. No trace edge can waive a text guard."""
    nodes = graph.nodes
    if not 0 < len(nodes) <= MAX_NODES or not 0 < len(graph.roots) <= MAX_ROOTS:
        raise ValueError('invalid graph size')
    if len({v.pc for v in nodes}) != len(nodes):
        raise ValueError('duplicate graph block')

    def destinations(indices):
        if len(set(indices)) != len(indices) or any(
                type(k) is not int or not 0 <= k < len(nodes) for k in indices):
            raise ValueError('invalid graph index')
        return {nodes[k].pc for k in indices}

    destinations(graph.roots)
    for node in nodes:
        seq = blocks.get(node.pc)
        if not seq or node.steps != len(seq) or node.size != _size(node.pc, seq, starts, spans):
            raise ValueError('stale graph block')
        kind, permitted = _edges(seq, continuations)
        if node.kind != kind or not destinations(node.successors).issubset(permitted):
            raise ValueError('invalid graph edge')
        if kind == 'ret' and len(node.successors) > MAX_RETURNS:
            raise ValueError('too many graph continuations')
