"""Defer one integer flag producer across an edge to a full overwrite."""
from dataclasses import dataclass

# Closed list of flag-independent prefixes. Unknown instructions, partial
# writes (including INC/DEC) and conditional writes (shifts) are barriers.
TRANSPARENT = frozenset("""
    mov movabs movzx movsx movsxd lea nop push pop not cdq cqo cdqe cwde
    vmovss vmovsd vmovlps vmovlpd vmovaps vmovups vmovdqu vmovq vmovd
    vaddss vsubss vmulss vdivss vaddps vsubps vmulps vxorps vxorpd
""".split())


@dataclass(frozen=True)
class Recipe:
    op: str
    bits: int

    def condition(self, cc):
        # Use signed casts only for signed comparisons.
        a, b = 'flag_a', 'flag_b'
        if self.op == 'sub':
            if cc >= 12:
                a, b = f'int{self.bits}_t({a})', f'int{self.bits}_t({b})'
            symbol = {2: '<', 4: '==', 6: '<=', 12: '<', 14: '<='}.get(cc & ~1)
            if not symbol:
                return None
            test = f'{a} {symbol} {b}'
        elif self.op == 'add':
            if cc not in (4, 5):
                return None
            test = f'uint{self.bits}_t({a} + {b}) == 0'
        elif cc in (4, 5):
            test = f'{a} == 0'
        elif cc in (8, 9, 12, 13, 14, 15):
            symbol = '<=' if cc >= 14 else '<'
            test = f'int{self.bits}_t({a}) {symbol} 0'
        else:
            return None
        return f'!({test})' if cc & 1 else test

    def recover(self):
        if self.op == 'logic':
            return f'integer::logic(flags, flag_a, {self.bits});'
        return f'integer::add(flags, flag_a, flag_b, {self.bits}, {int(self.op == "sub")});'


def producer(i, body):
    if i.mnemonic in ('add', 'sub', 'cmp'):
        op = 'add' if i.mnemonic == 'add' else 'sub'
        helper = 'm.add('
    elif i.mnemonic in ('test', 'and', 'or', 'xor'):
        op, helper = 'logic', 'm.logic('
    else:
        return None
    # The admitted forms have a single unconditional helper. A memory
    # operand may fail before it, never after the flag update.
    text = '\n'.join(body)
    if text.count(helper) != 1 or 'return;' in text.split(helper)[1]:
        raise ValueError('unexpected graph flag producer')
    return Recipe(op, 8*i.operands[0].size)


def transparent(i, body):
    # Also inspect the emitted helpers in case a supported lowering
    # changes. fp::compare synchronizes with the Machine flag word.
    effects = ('m.add(', 'm.logic(', 'm.cond(', 'm.flags', 'fp::compare(')
    return i.mnemonic in TRANSPARENT and not any(x in line for line in body for x in effects)


def overwrite(seq):
    for j, (i, body, _, _) in enumerate(seq):
        if producer(i, body):
            return j
        if not transparent(i, body):
            break
    return None


class Recovery:
    def __init__(self, recipes, incoming):
        self.incoming = incoming
        self.tags = {r: j+1 for j, r in enumerate(dict.fromkeys(recipes))}

    def declarations(self):
        yield '  uint64_t flag_a = 0;'
        if any(len(choices) > 1 for choices in self.incoming.values()):
            yield '  unsigned flag_tag = 0;'
        if any(r.op != 'logic' for r in self.tags):
            yield '  uint64_t flag_b = 0;'
            yield '  auto deferred_add = [&](uint64_t a, uint64_t b, unsigned bits, bool sub) {'
            yield '    flag_a = a & mask(bits); flag_b = b & mask(bits);'
            yield '    return (sub ? flag_a - flag_b : flag_a + flag_b) & mask(bits);'
            yield '  };'
        if any(r.op == 'logic' for r in self.tags):
            yield '  auto deferred_logic = [&](uint64_t value, unsigned bits) {'
            yield '    return flag_a = value & mask(bits);'
            yield '  };'

    def recover(self, choices, stmt):
        if not choices or (len(choices) == 1 and choices[0] is None):
            return stmt
        if len(choices) == 1:
            recover = choices[0].recover()
        else:
            recover = ' '.join(f'if (flag_tag == {self.tags[r]}) {r.recover()}'
                               for r in choices if r is not None)
        return '{ ' + recover + ' ' + stmt + ' }'


class Plan(Recovery):
    def __init__(self, sources, targets, incoming, zero):
        self.zero = zero
        super().__init__(sources.values(), incoming)
        self.sources = sources
        self.targets = targets

    def edge(self, u, v, stmt):
        recipe = self.sources.get(u)
        if v not in self.targets:
            if recipe:
                return '{ ' + recipe.recover() + ' ' + stmt + ' }'
        elif len(self.incoming[v]) > 1 and u is not None:
            # Only mixed joins need a discriminator. External entries
            # start with zero. No test is executed on the normal path.
            return f'{{ flag_tag = {self.tags.get(recipe, 0)}; {stmt} }}'
        return stmt

    def exit(self, v, stmt):
        if v in self.zero:
            return '{ flags = (flags & ~0x8d5u) | 0x44u; ' + stmt + ' }'
        return self.recover(self.incoming.get(v, ()), stmt)


def plan(graph, blocks, hot=None):
    seqs = [blocks[node.pc] for node in graph.nodes]
    kills = [overwrite(seq) for seq in seqs]
    sources, targets = {}, {}
    for u, node in enumerate(graph.nodes):
        seq = seqs[u]
        cc = seq[-1][3]
        if len(seq) < 2 or cc is None or seq[-1][1]:
            continue
        recipe = producer(*seq[-2][:2])
        if recipe and recipe.condition(cc):
            for v in node.successors:
                if kills[v] is not None:
                    sources[u] = recipe
                    targets[v] = kills[v]
    # Keep the normal recipe unless every possible ingress proves the
    # same result. A trace selects candidates, never proves a flag value.
    zero = set(targets).difference(graph.roots) if hot else set()
    if zero:
        from native_integer import zero_flag_edge
    incoming = {v: [None] if v in graph.roots else [] for v in targets}
    for u, node in enumerate(graph.nodes):
        for v in node.successors:
            if v in zero and (u not in sources or hot.get(node.pc) != graph.nodes[v].pc or
                              not zero_flag_edge(seqs[u], graph.nodes[v].pc)):
                zero.remove(v)
            if v in targets and sources.get(u) not in incoming[v]:
                incoming[v].append(sources.get(u))
    return Plan(sources, targets, incoming, zero)
