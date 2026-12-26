"""Bound the guest charges between checks in a validated native graph."""
from dataclasses import dataclass

from native_graph import MAX_NODES


@dataclass(frozen=True)
class Plan:
    gates: frozenset[int]
    need: tuple[int, ...]


def plan(graph, blocks):
    """Check every arrival at a root or DFS back-edge destination."""
    nodes = graph.nodes
    if not graph.roots or not 0 < len(nodes) <= MAX_NODES:
        raise ValueError('invalid budget graph')
    for node in nodes:
        seq = blocks.get(node.pc)
        if not seq or type(node.steps) is not int or node.steps != len(seq):
            raise ValueError('invalid graph charge count')

    gates = set(graph.roots)
    active, done = set(), set()
    postorder = []

    def visit(k):
        if type(k) is not int or not 0 <= k < len(nodes):
            raise ValueError('invalid budget graph index')
        if k in active:
            gates.add(k)
        elif k not in done:
            active.add(k)
            for v in nodes[k].successors:
                visit(v)
            active.remove(k)
            done.add(k)
            postorder.append(k)

    for root in graph.roots:
        visit(root)
    if len(done) != len(nodes):
        raise ValueError('unreachable budget graph node')

    # Removing edges into gates breaks every cycle. After charging u,
    # enough budget must remain for any successor without its own check.
    need = [0] * len(nodes)
    for u in postorder:
        tail = [need[v] for v in nodes[u].successors if v not in gates]
        need[u] = nodes[u].steps + max(tail, default=0)
        if 0 in tail or need[u] >= 1 << 64:
            raise ValueError('invalid graph budget bound')
    return Plan(frozenset(gates), tuple(need))
