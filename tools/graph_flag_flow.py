"""Defer full integer flag writes across validated native graph paths."""

from graph_flags import Recipe, Recovery, producer, transparent


# PASS operations can still refuse. Their refusal uses the state immediately
# before the operation. Partial flag writes and unrecognized helpers stop flow.
PASS, BARRIER = object(), object()
EAGER = (None,)


def effect(i, body, cc, previous):
    writer = producer(i, body)
    if writer:
        return writer
    if cc is not None:
        # Only a local, unambiguous recipe may replace a branch's flag read.
        if not body and previous is not None and previous.condition(cc):
            return PASS
        return BARRIER
    if transparent(i, body):
        return PASS
    if i.mnemonic in ('call', 'ret', 'jmp'):
        observers = ('m.add(', 'm.logic(', 'm.cond(', 'm.flags', 'fp::compare(')
        if not any(x in line for line in body for x in observers):
            return PASS
    return BARRIER


def classify(seq):
    row, previous = [], None
    for i, body, _, cc in seq:
        kind = effect(i, body, cc, previous)
        row.append(kind)
        if kind is not PASS:
            previous = kind if isinstance(kind, Recipe) else None
    return row


def select(nodes, effects):
    # Least fixed point. A transparent cycle alone cannot justify deferral.
    # A path to ANY full overwrite is useful, provided all other paths
    # recover the saved recipe before observing the old flags.
    first = [next((e for e in row if e is not PASS), PASS) for row in effects]
    accepts = {k for k, e in enumerate(first) if isinstance(e, Recipe)}
    while True:
        more = {k for k, node in enumerate(nodes)
                if first[k] is PASS and any(v in accepts for v in node.successors)}
        if more <= accepts:
            break
        accepts.update(more)

    writers = {}
    for k, node in enumerate(nodes):
        useful = any(v in accepts for v in node.successors)
        for j in reversed(range(len(effects[k]))):
            kind = effects[k][j]
            if isinstance(kind, Recipe):
                if useful:
                    writers[k, j] = kind
                useful = True
            elif kind is BARRIER:
                useful = False
    return accepts, writers


def entries(graph, effects, accepts, writers):
    # The last non-transparent instruction either supplies the next recipe
    # or leaves concrete flags. A transparent node forwards its entire set.
    incoming = {k: [None] if k in graph.roots or k not in accepts else []
                for k in range(len(graph.nodes))}
    last = [next((j for j in reversed(range(len(row))) if row[j] is not PASS), None)
            for row in effects]
    changed = True
    while changed:
        changed = False
        for u, node in enumerate(graph.nodes):
            outgoing = incoming[u] if last[u] is None else (writers.get((u, last[u])),)
            for v in node.successors:
                if v in accepts:
                    for recipe in outgoing:
                        if recipe not in incoming[v]:
                            incoming[v].append(recipe)
                            changed = True
    return {k: tuple(row) or EAGER for k, row in incoming.items()}


class Flow(Recovery):
    def __init__(self, graph, blocks):
        effects = [classify(blocks[n.pc]) for n in graph.nodes]
        self.accepts, self.writers = select(graph.nodes, effects)
        incoming = entries(graph, effects, self.accepts, self.writers)
        super().__init__(self.writers.values(), incoming)
        self.effects, self.states = effects, []
        for k, row in enumerate(effects):
            states = [incoming[k]]
            for j, kind in enumerate(row):
                if kind is BARRIER and states[-1] != EAGER:
                    raise ValueError('pending flags at an observer')
                states.append(states[-1] if kind is PASS else (self.writers.get((k, j)),))
            self.states.append(states)

    def check(self, k, j, i, body, cc):
        # Recheck after operand binding or scalar forwarding. The emitter
        # checks each original helper against the canonical lowering first.
        previous = self.states[k][j]
        if cc is not None and previous == EAGER:
            return
        before = previous[0] if len(previous) == 1 else None
        if effect(i, body, cc, before) != self.effects[k][j]:
            raise ValueError('changed graph flag flow')

    def condition(self, k):
        choices = self.states[k][-1]
        if len(choices) != 1:
            raise ValueError('ambiguous graph branch flags')
        return choices[0]

    def edge(self, u, v, stmt):
        if u is None:
            return stmt  # Each external root starts with concrete flags.
        outgoing = self.states[u][-1]
        if v not in self.accepts:
            return self.recover(outgoing, stmt)
        if len(outgoing) == 1 and len(self.incoming[v]) > 1:
            return f'{{ flag_tag = {self.tags.get(outgoing[0], 0)}; {stmt} }}'
        # A mixed set can only pass through a transparent node. Its
        # discriminator is already correct, including across backedges.
        return stmt
