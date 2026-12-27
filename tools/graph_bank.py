"""Plan graph-local general registers. No runtime validity or dirty bits."""
from dataclasses import dataclass
import re

from native_region import FLAGS, GPR, modified


def slots(mask):
    return (r for r in range(16) if mask & (1 << r))


def refs(text):
    mask = 0
    if re.search(r'\b(?:m\.r|regs)\b', GPR.sub('', text)):
        raise ValueError('indirect graph register')
    for operand in GPR.findall(text):
        r = int(operand)
        if r >= 16:
            raise ValueError('invalid graph register')
        mask |= 1 << r
    return mask


@dataclass(frozen=True)
class Bank:
    incoming: tuple
    resident: tuple
    touched: tuple
    # Row k contains the cumulative writes after each instruction in k.
    writes: tuple

    def dirty(self, k, instruction=-1):
        return self.incoming[k] | self.writes[k][instruction]

    def missing(self, u, v):
        available = 0 if u is None else self.resident[u] | self.touched[u]
        return self.resident[v] & ~available

    @staticmethod
    def validate(insn, original, body, guard):
        # Compare individual writes. A cumulative mask would hide an
        # accidental second write to a register already dirty in this block.
        if guard and not re.fullmatch(
                r'm\.(?:ram<[01]>|stack_ram<[01], [01]>)\(regs\[\d+\] \+ 0x[0-9a-f]+ULL, \d+\)', guard):
            raise ValueError('unexpected graph register guard')
        used = refs('\n'.join([guard, *body]))
        allowed = refs('\n'.join(original))
        actual = modified(insn, [line.replace('regs[', 'm.r[') for line in body])
        if used & ~allowed or (actual ^ modified(insn, original)) & ~FLAGS:
            raise ValueError('changed graph register operands')

    def publisher(self):
        yield '  [[maybe_unused]] uint64_t regs[16];'
        yield '  auto publish_bank = [&]([[maybe_unused]] uint16_t mask) __attribute__((always_inline)) {'
        written = 0
        for row in self.writes:
            written |= row[-1]
        for r in slots(written):
            yield f'    if (mask & {1 << r}) m.r[{r}] = regs[{r}];'
        yield '  };'


def plan(graph, blocks, lower):
    touched, writes = [], []
    parents = [[] for _ in graph.nodes]
    for k, node in enumerate(graph.nodes):
        for v in node.successors:
            parents[v].append(k)
        seen = dirty = 0
        row = []
        for i, body, *_ in blocks[node.pc]:
            if body != lower(i)[0]:
                raise ValueError('noncanonical graph register helper')
            used = refs('\n'.join(body))
            changed = modified(i, body) & ~FLAGS
            if changed & ~used:
                raise ValueError('missing graph register output')
            seen |= used
            dirty |= changed
            row.append(dirty)
        touched.append(seen)
        writes.append(tuple(row))

    # Carry touched values across joins and loops. Each edge supplies
    # missing inputs from the backing bank, including external entries.
    # Only possible writes need to be published on recovery.
    incoming = [0] * len(parents)
    resident = [0] * len(parents)
    changed = True
    while changed:
        changed = False
        for v, sources in enumerate(parents):
            pending = available = 0
            for u in sources:
                pending |= incoming[u] | writes[u][-1]
                available |= resident[u] | touched[u]
            if pending != incoming[v] or available != resident[v]:
                incoming[v] = pending
                resident[v] = available
                changed = True
    return Bank(tuple(incoming), tuple(resident), tuple(touched), tuple(writes))
