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


def move(i, body):
    """Recognize only the existing unaligned, narrow vector_move lowering.

    Borrow its exact address expression unless bind_node supplies a grant.
    A different lowering, including a future register merge, is a barrier.
    """
    if i.mnemonic not in ('vmovss', 'vmovsd', 'vmovlps', 'vmovlpd') or len(body) != 1 or len(i.operands) != 2:
        return None
    dst, src = i.operands
    load = src.type == X86_OP_MEM
    reg, mem = (dst, src) if load else (src, dst)
    if reg.type != X86_OP_REG or mem.type != X86_OP_MEM or mem.size not in (4, 8):
        return None
    name = i.reg_name(reg.reg)
    if not name.startswith('xmm') or not 0 <= int(name[3:]) < 16:
        return None
    index = int(name[3:])
    op = 'load' if load else 'store'
    prefix, suffix = f'if (!m.{op}_vec<{mem.size},0>(', f', {index})) return;'
    line = body[0]
    if line.startswith(prefix) and line.endswith(suffix):
        return Move(index, load, mem.size, line[len(prefix):-len(suffix)])


@dataclass(frozen=True)
class Plan:
    reg: Optional[int] = None
    incoming: frozenset[int] = frozenset()


def plan(graph, blocks, hits):
    """A bit means all arrivals have a pending value, possibly different.

    The profile ranks opportunities only. Every root can be entered from
    outside and each unfamiliar vector operation observes the entire bank.
    """
    events = [[move(i, body) for i, body, _, _ in blocks[node.pc] if i.mnemonic.startswith('v')]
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
    return Plan(reg, frozenset(k for k, mask in enumerate(before) if mask & (1 << reg)))


def load_bit(i):
    """Only after verifying an exact canonical load_vec lowering."""
    dst = i.operands[0]
    if dst.type != X86_OP_REG or not i.reg_name(dst.reg).startswith('xmm'):
        raise ValueError('unexpected graph vector destination')
    return 1 << int(i.reg_name(dst.reg)[3:])


def known_high(graph, blocks, scalar):
    """Zeros established by all incoming paths in a narrow-only graph.

    Inputs to every external entry remain unknown even on loop backedges.
    A pending scalar has not necessarily cleared YMMH. Only a mandatory
    publication or a successful canonical bank load establishes a fact.
    """
    parents = [[] for _ in graph.nodes]
    clears = []
    for u, node in enumerate(graph.nodes):
        for v in node.successors:
            parents[v].append(u)
        pending = scalar is not None and u in scalar.incoming
        mask = 0
        for i, body, _, _ in blocks[node.pc]:
            if not i.mnemonic.startswith('v'):
                continue
            if scalar and scalar.reg is not None:
                access = move(i, body)
                if access is None and pending:
                    mask |= 1 << scalar.reg
                    pending = False
                if access and access.reg == scalar.reg and access.load:
                    pending = True
                    continue
            if any(line.startswith('if (!m.load_vec<') for line in body):
                mask |= load_bit(i)
        clears.append(mask)

    before = [0]*len(clears)
    while True:
        after = [v | mask for v, mask in zip(before, clears)]
        merged = [reduce(and_, (after[u] for u in pred)) if pred and k not in graph.roots else 0
                  for k, pred in enumerate(parents)]
        if merged == before:
            return before
        before = merged
