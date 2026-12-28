"""Rank training chunks for branch layout without introducing graph edges."""
from collections import Counter

if __package__:
    from . import graph_prefix
else:
    import graph_prefix


def paths(graphs, words, limit):
    """Use the disjoint 32-block chunks and tie order of native_path_study."""
    if type(limit) is not int or not 1 <= limit <= 64:
        raise ValueError('expected 1..64 hot paths')
    roots, edges, steps = graph_prefix._index(graphs)
    counts = Counter()
    chunk = []

    def record():
        counts[tuple(chunk)] += 1
        if len(counts) > graph_prefix.MAX_PREFIXES:
            raise ValueError('too many distinct training chunks')
        chunk.clear()

    for pc, start in graph_prefix._entries(words, roots, edges):
        if chunk and (start or len(chunk) == 32):
            record()
        chunk.append(pc)
    if chunk:
        record()

    def score(path):
        return counts[path] * sum(steps[pc] for pc in path), path

    return tuple(sorted(counts, key=score, reverse=True)[:limit])


def select(graphs, blocks, hits, limit, words):
    """Give each shared label one preference from native_graph's training hits.

    A direct branch can favor an ordinary side exit. A return can only
    favor an existing local comparison. A CALL continuation is not a jump.
    """
    graphs = tuple(graphs)
    chosen = {pc for path in paths(graphs, words, limit) for pc in path}
    preferred = {}
    for graph in graphs:
        for node in graph.nodes:
            pc = node.pc
            if pc not in chosen:
                continue
            if node.kind == 'ret':
                targets = [graph.nodes[v].pc for v in node.successors]
            else:
                out = blocks[pc][-1][2]
                targets = out if node.kind == 'branch' else out[:1]
            observed = (v for v in targets if hits.get((pc, v), 0) > 0)
            preferred[pc] = max(observed, key=lambda v: (hits[pc, v], -v), default=None)
    return preferred
