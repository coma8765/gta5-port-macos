"""Keep one low XMM value in a graph local. No guest accesses are elided."""
from dataclasses import dataclass
from functools import reduce
from operator import and_
from typing import Optional

from fex_regions_aot import X86_OP_MEM, X86_OP_REG


@dataclass(frozen=True)
class Move:
    reg: int
    load: bool
    width: int
    address: str
    aligned: bool = False


def move(i, body, *, mixed_slot=False):
    """Recognize narrow vector_move helpers and optional VEX.128 memory moves.

    Borrow its exact address expression unless bind_node supplies a grant.
    A different lowering, including a future register merge, is a barrier.
    """
    wide = mixed_slot and i.mnemonic in ('vmovaps', 'vmovups')
    if not wide and i.mnemonic not in ('vmovss', 'vmovsd', 'vmovlps', 'vmovlpd'):
        return None
    if len(body) != 1 or len(i.operands) != 2:
        return None
    dst, src = i.operands
    load = src.type == X86_OP_MEM
    reg, mem = (dst, src) if load else (src, dst)
    widths = (16,) if wide else (4, 8)
    if reg.type != X86_OP_REG or mem.type != X86_OP_MEM or mem.size not in widths:
        return None
    name = i.reg_name(reg.reg)
    if not name.startswith('xmm') or not 0 <= int(name[3:]) < 16:
        return None
    index = int(name[3:])
    op = 'load' if load else 'store'
    aligned = i.mnemonic == 'vmovaps'
    prefix, suffix = f'if (!m.{op}_vec<{mem.size},{int(aligned)}>(', f', {index})) return;'
    line = body[0]
    if line.startswith(prefix) and line.endswith(suffix):
        return Move(index, load, mem.size, line[len(prefix):-len(suffix)], aligned)


@dataclass(frozen=True)
class Plan:
    reg: Optional[int] = None
    incoming: frozenset[int] = frozenset()
    wide: bool = False


def plan(graph, blocks, hits, *, mixed_slot=False):
    """A bit means all arrivals have a pending value, possibly different.

    The profile ranks opportunities only. Every root can be entered from
    outside and each unfamiliar vector operation observes the entire bank.
    """
    events = [[move(i, body, mixed_slot=mixed_slot) for i, body, _, _ in blocks[node.pc]
               if i.mnemonic.startswith('v')]
              for node in graph.nodes]
    parents = [[] for _ in graph.nodes]
    incoming, outgoing = [0]*len(events), [0]*len(events)
    for u, node in enumerate(graph.nodes):
        for v in node.successors:
            parents[v].append(u)
            weight = hits.get((node.pc, graph.nodes[v].pc), 0)
            outgoing[u] += weight
            incoming[v] += weight

    def walk(k, mask, score=None):
        for access in events[k]:
            if access is None:
                mask = 0
                continue
            bit = 1 << access.reg
            if score is not None and mask & bit:
                # A new load supersedes the old bank write. A store
                # forwards its source while still writing guest memory.
                score[access.reg] += max(1, incoming[k], outgoing[k])
            if access.load:
                mask |= bit
        return mask

    before = [0]*len(events)
    while True:
        after = [walk(k, mask) for k, mask in enumerate(before)]
        merged = [reduce(and_, (after[u] for u in pred)) if pred and k not in graph.roots else 0
                  for k, pred in enumerate(parents)]
        if merged == before:
            break
        before = merged

    score = [0]*16
    for k, mask in enumerate(before):
        walk(k, mask, score)
    if not any(score):
        return Plan()
    reg = score.index(max(score))
    # A narrow load defines the entire XMM value through zero extension.
    # Every path can therefore use the same slot even at mixed-width joins.
    wide = mixed_slot and any(a and a.reg == reg and a.width == 16 for seq in events for a in seq)
    return Plan(reg, frozenset(k for k, mask in enumerate(before) if mask & (1 << reg)), wide)
