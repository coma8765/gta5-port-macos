"""Keep one low XMM value in a graph local. No guest accesses are elided."""
from dataclasses import dataclass
from functools import reduce
from operator import and_
from typing import Optional
import re

from fex_regions_aot import X86_OP_MEM, X86_OP_REG
from native_legacy import OPS as LEGACY


def vector_instruction(i):
    # Legacy SSE helpers also observe the resident XMM bank. Treat unknown
    # lane use conservatively, including a destructive destination read.
    return i.mnemonic.startswith('v') or i.mnemonic in LEGACY or i.mnemonic in ('fxsave', 'fxrstor')


@dataclass(frozen=True)
class Move:
    reg: int
    load: bool
    width: int
    address: str


def move(i, body):
    """Recognize only the unaligned scalar move lowering.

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
    prefix, suffix = f'if (!m.{op}_vec<{mem.size}>(', f', {index})) return;'
    line = body[0]
    if line.startswith(prefix) and line.endswith(suffix):
        return Move(index, load, mem.size, line[len(prefix):-len(suffix)])


# Eight 32-bit lanes per split YMM register, above the scalar mask.
VECTORS = ((1 << 128) - 1) << 17


def lanes(reg, count=8):
    return ((1 << count) - 1) << (17 + 8*reg)


def vector_effects(i, body):
    access = move(i, body)
    if access:
        # The checked VEX load zeroes every lane above its payload.
        if access.load:
            return 0, lanes(access.reg)
        return lanes(access.reg, access.width // 4), 0
    if len(body) == 1:
        copy = re.fullmatch(r'fp::copy<([01])>\(m, (\d+), (\d+)\);', body[0])
        if copy:
            wide, dst, src = map(int, copy.groups())
            return lanes(src, 8 if wide else 4), lanes(dst)
    if i.mnemonic == 'vsqrtss' and any('fp::root(' in line for line in body):
        # The checked legacy helper preserves every lane except lane zero.
        dst = int(i.reg_name(i.operands[0].reg)[3:])
        return VECTORS, lanes(dst, 1)
    return VECTORS, 0


def barrier(i, body, transfer):
    if not transfer:
        return 0xffff
    reads, writes = vector_effects(i, body)
    return sum(1 << r for r in range(16) if lanes(r) & (reads | writes))


@dataclass(frozen=True)
class Plan:
    reg: Optional[int] = None
    incoming: frozenset[int] = frozenset()


def plan(graph, blocks, hits, *, transfer=False):
    """A bit means all arrivals have a pending value, possibly different.

    The profile ranks opportunities only. Every root can be entered from
    outside and each unfamiliar vector operation observes the entire bank.
    """
    events = [[move(i, body) or barrier(i, body, transfer)
               for i, body, _, _ in blocks[node.pc] if vector_instruction(i)]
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
            if isinstance(access, int):
                mask &= ~access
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
