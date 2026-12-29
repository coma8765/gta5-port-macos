"""Offline state transfer for validated native graph edges."""
import re
from functools import reduce
from operator import or_

from graph_scalar import vector_effects, vector_instruction
from native_region import FLAGS, GPR, modified

GPRS = FLAGS - 1
ASSIGN = re.compile(r'm\.r\[\d+\]\s*=(?!=)')


def gpr_effects(i, body):
    text = '\n'.join(body)
    if re.search(r'\b(?:m\.r|regs)\b', GPR.sub('', text)):
        raise ValueError('indirect graph register')
    if any(int(reg) >= 16 for reg in GPR.findall(text)):
        raise ValueError('invalid graph register')
    # Only discard the LHS of an unconditional assignment. Narrow writes,
    # RMW, implicit stack deltas and conditional merges read the old value.
    uses = 0
    for reg in GPR.findall(ASSIGN.sub('', text)):
        uses |= 1 << int(reg)
    return uses, modified(i, body)


def check_binding(i, original, body, guard, operand):
    # Grants can replace references, but a bound operand must not invent
    # a new input or change which registers need recovery at the next cut.
    if guard and not re.fullmatch(
            r'm\.(?:(?:ram<[01]>|stack_ram<[01], [01]>)\(regs\[\d+\] \+ 0x[0-9a-f]+ULL, \d+(?:, \d+)?\)'
            r'|affine_ram<[01]>\(regs\[\d+\], -?\d+LL, \d+\))', guard):
        raise ValueError('changed graph register guard')
    if operand is not None:
        # Only the address expression may change in a rebound helper.
        if len(original) != len(body):
            raise ValueError('changed graph register helper')
        for old, new in zip(original, body):
            if old != new:
                prefix, found, suffix = new.partition(operand)
                if not found or not old.startswith(prefix) or not old.endswith(suffix):
                    raise ValueError('changed graph register helper')
    before, writes = gpr_effects(i, original)
    bound = [line.replace('regs[', 'm.r[') for line in [guard, *body]]
    after, changed = gpr_effects(i, bound)
    if after & ~before or (writes ^ changed) & GPRS:
        raise ValueError('changed graph register operands')


def effects(i, body, out, cc):
    uses, defs = gpr_effects(i, body)
    text = '\n'.join(body)
    if cc is not None or any(x in text for x in ('m.flags', 'm.cond(')) or i.mnemonic in (
            'inc', 'dec', 'lock inc', 'lock dec', 'shl', 'shr', 'sar'):
        uses |= FLAGS
    if vector_instruction(i):
        reads, writes = vector_effects(i, body)
        uses |= reads
        defs |= writes
    return uses, defs


def block_effects(seq, writes=None):
    uses = defs = 0
    for instruction in seq:
        read, written = effects(*instruction)
        uses |= read & ~defs
        defs |= written
        if writes is not None:
            writes.append(defs)
    return uses, defs


def slots(bits):
    return (r for r in range(16) if bits & (1 << r))


class Bank:
    def __init__(self, graph, blocks, ranges, frame):
        nodes = graph.nodes
        self.writes = [[0] for _ in nodes]
        self.live = []
        for k, node in enumerate(nodes):
            read, _ = block_effects(blocks[node.pc], self.writes[k])
            # A proof can run before the first instruction using the base.
            if k in ranges:
                read |= 1 << 4
            if frame and k in frame.ranges:
                read |= 1 << 5
            self.live.append(read)

        # Normal-path liveness is a backward may analysis. Recovery is
        # independent. Even an immediately overwritten value is visible on
        # a failed entry guard, memory refusal or short budget.
        self.dirty = [0]*len(nodes)
        changed = True
        while changed:
            changed = False
            for u, node in enumerate(nodes):
                written = self.writes[u][-1]
                for v in node.successors:
                    live = self.live[u] | (self.live[v] & ~written)
                    dirty = self.dirty[v] | self.dirty[u] | (written & GPRS)
                    if live != self.live[u] or dirty != self.dirty[v]:
                        self.live[u], self.dirty[v] = live, dirty
                        changed = True
        self.valid = [(live & GPRS) | dirty for live, dirty in zip(self.live, self.dirty)]

    def edge(self, u, v, stmt):
        # A value dirty on a different predecessor may be clean on this
        # one. Load that value from the bank only on the missing path.
        have = 0 if u is None else self.valid[u] | self.writes[u][-1]
        missing = self.valid[v] & ~have
        if not missing:
            return stmt
        fills = ' '.join(f'regs[{r}] = m.r[{r}];' for r in slots(missing))
        return '{ ' + fills + ' ' + stmt + ' }'

    def mask(self, k, done):
        return self.dirty[k] | (self.writes[k][done] & GPRS)

    def publish(self):
        # The always-inline save receives only constant masks.
        written = reduce(or_, (row[-1] for row in self.writes), 0)
        for r in slots(written):
            yield f'    if (dirty & {1 << r}) m.r[{r}] = regs[{r}];'
