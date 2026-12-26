"""Offline prefix coverage within already validated native graphs.

An entry trace measures opportunities, not retirement. A prefix can only
follow the graph's own successors and cannot introduce a new entry point.
"""
from collections import Counter


MAX_NODES = 512
MAX_COPIES = 128
MAX_DEPTH = 64
MIN_VISITS = 128
MAX_WORDS = 1 << 24  # Same 128 MiB limit as native_region.trace_words.
MAX_PREFIXES = 65536  # Bound distinct training paths even on noisy traces.


def _index(graphs):
    roots, edges, steps = set(), {}, {}
    for graph in graphs:
        nodes = graph.nodes

        def targets(indices):
            result = set()
            for i in indices:
                if type(i) is not int or not 0 <= i < len(nodes) or nodes[i].pc in result:
                    raise ValueError('invalid graph index')
                result.add(nodes[i].pc)
            return result

        if not graph.roots:
            raise ValueError('missing graph root')
        for node in nodes:
            if (type(node.pc) is not int or not 0 < node.pc < 1 << 47 or node.pc in steps or
                    type(node.steps) is not int or node.steps <= 0):
                raise ValueError('invalid or overlapping graph block')
            steps[node.pc] = node.steps
        roots.update(targets(graph.roots))
        for node in nodes:
            edges[node.pc] = targets(node.successors)
    return roots, edges, steps


def _entries(words, roots, edges):
    """A missing edge ends the fragment. Its destination may itself be a root."""
    previous = None
    for i, pc in enumerate(words):
        if i >= MAX_WORDS or type(pc) is not int or not 0 <= pc < 1 << 64:
            raise ValueError('invalid or oversized prefix trace')
        start = pc not in edges.get(previous, ())
        if start and pc not in roots:
            previous = None
            continue
        yield pc, start
        previous = pc


def select(graphs, words, limit):
    """Rank observed prefixes globally by frequency, then lexicographic PC path."""
    if type(limit) is not int or not 1 <= limit <= MAX_NODES:
        raise ValueError('invalid prefix limit')
    roots, edges, _ = _index(graphs)
    counts = Counter()
    path = ()
    for pc, start in _entries(words, roots, edges):
        if start:
            path = ()
        if len(path) < MAX_DEPTH:
            path += (pc,)
            counts[path] += 1
            if len(counts) > MAX_PREFIXES:
                raise ValueError('too many distinct graph prefixes')
    # A parent always has at least its child's count and wins equal-count
    # ties. Taking the first limit paths thus keeps every ancestor.
    eligible = (p for p, n in counts.items() if len(p) == 1 or n >= MIN_VISITS)
    return tuple(sorted(eligible, key=lambda p: (-counts[p], p))[:limit])


def _validate(roots, edges, paths):
    selected = set()
    for p in paths:
        if (len(selected) >= MAX_NODES or type(p) is not tuple or not 1 <= len(p) <= MAX_DEPTH or
                any(type(pc) is not int for pc in p) or p in selected):
            raise ValueError('invalid graph prefix')
        if len(p) == 1:
            if p[0] not in roots:
                raise ValueError('prefix outside graph roots')
        elif p[:-1] not in selected or p[-1] not in edges[p[-2]]:
            raise ValueError('missing prefix parent or graph edge')
        selected.add(p)
    return selected


def execution(graphs, paths):
    """Check a bounded parent-first plan and compute exact path and root budgets."""
    if type(paths) is not tuple or not 1 <= len(paths) <= MAX_COPIES:
        raise ValueError('invalid executable prefix count')
    roots, edges, steps = _index(graphs)
    _validate(roots, edges, paths)
    costs, need = {}, {}
    for path in paths:
        n = steps[path[-1]]
        if n > 64:  # Same block cut as arm_native.inventory.
            raise ValueError('oversized prefix block')
        costs[path] = costs.get(path[:-1], 0) + n
        need[path[0]] = max(need.get(path[0], 0), costs[path])
    return costs, need


def replay(graphs, words, paths):
    """Count one matched prefix per fragment, then resume generic graph execution."""
    roots, edges, steps = _index(graphs)
    selected = _validate(roots, edges, paths)

    starts = visits = total = continuations = 0
    path = ()
    for pc, start in _entries(words, roots, edges):
        if start:
            path = (pc,) if (pc,) in selected else ()
            starts += bool(path)
        elif path:
            path += (pc,)
            if path not in selected:
                continuations += 1
                path = ()
        if path:
            visits += 1
            total += steps[pc]
    return dict(starts=starts, visits=visits, steps=total, continuations=continuations)
