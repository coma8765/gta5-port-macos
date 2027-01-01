"""Offline static execution plans, keyed by guest PC and execution variant.

The instruction stream supplies bytes, operations and ordinary edges. Dedicated
variants add (head, bytes remaining, retired prefix, admission, binding, exit).
A refusal publishes the current PC with only the indicated prefix charged.
Admission describes the entry guard and its short-budget path. Stop/service
exclude the guarded byte interval and cancellation is tested before entry.
Shared heads refer to the independently decoded resume stream.
"""
from functools import partial
from heapq import merge
import re

import arm_native as arm
import graph_flag_flow
import graph_grants
import graph_offsets
import graph_scalar
import graph_state
import native_frame
import native_graph_emit
import native_region


def _bindings(seq, guards, operands, pages=None, probes=()):
    # Identify temporary pointers by the proof that created them, never by
    # a generated variable name. Keep permission, width and displacement.
    names = {name: f'@guard{j}' for j, (name, _) in guards.items()}
    names.update((name, f'@probe{j}') for j, (name, _) in enumerate(probes))
    for j, (i, *_) in enumerate(seq):
        guard = guards[j][1] if j in guards else None
        operand = operands.get(j)
        if operand and names:
            operand = re.sub(r'\b\w+\b', lambda m: names.get(m[0], m[0]), operand)
        if not operand and (address := native_graph_emit.fixed_read(i)) is not None:
            if pages is None or (address & ~4095) in pages:
                operand = ('fixed', address)
        yield guard, operand


def _exit(site, blocks, shortcuts, predicted):
    i, _, edges, cc = site
    if options := shortcuts.get(i.address):
        return ('recall' if len(options) > 4 else 'verified-ret', sorted(options))
    if not edges:
        return 'indirect', native_region.service_call(i)
    predict = i.mnemonic == 'call' and len(edges) == 2 and edges[1] in predicted
    return cc, [(pc, pc in blocks) for pc in edges], predict


def _ordinary(items, blocks, shortcuts, predicted, pages, compact, *, bridge=False):
    for pc, seq in items:
        last = seq[-1][0]
        end = last.address + last.size
        if pc in compact:
            yield pc, 'compact', end - pc, 'resume'
            continue
        short = 'resume' if len(seq) > 1 and not bridge else 'return'
        admit = (end - pc, len(seq), short)
        retry = set()
        bindings = _bindings(seq, *arm.bind(seq, 'false', data=True, retry=retry), pages)
        for j, (site, binding) in enumerate(zip(seq, bindings)):
            if j in retry:
                binding = ('retry-each', binding[0]), binding[1]
            i = site[0]
            target = _exit(site, blocks, shortcuts, predicted) if i is last else None
            row = (i.address, 'bridge' if bridge else 'ordinary', pc, end - i.address,
                   j, admit, binding, target)
            # Bridges are outside the primary spans and exact-entry table.
            yield (*row, i.bytes.hex(), i.mnemonic, site[2], site[3]) if bridge else row


def _frames(blocks, shortcuts, compact):
    # Specialization is optional and bounded. Capture the actual selection,
    # then inspect the frame planner's grants without persisting C++ names.
    for pc, seq in blocks.items():
        if pc in compact or seq[-1][0].mnemonic != 'call':
            continue
        if not native_frame.trace(seq, blocks, shortcuts, data_offsets=True):
            continue
        edges = seq[-1][2]
        parts = [seq]
        inner = blocks[edges[0]]
        outer = None
        if inner[-1][0].mnemonic == 'call':
            outer = edges[1]
            parts.append(inner)
            edges = inner[-1][2]
        parts.extend(blocks[e] for e in edges)
        frame = native_frame.Frame(data_offsets=True)
        for index, part in enumerate(parts, -1 if outer else 0):
            frame.block(part, index, shortcuts, outer, False)
        admit = (sum(map(len, parts)), 'ordinary', sorted(frame.grants.items()), frame.forwarded)
        prefix = 0
        for k, part in enumerate(parts):
            head = part[0][0].address
            last = part[-1][0]
            end = last.address + last.size
            if k + 1 < len(parts):
                targets = [parts[k+1][0][0].address]
            else:
                options = [outer] if outer else shortcuts.get(last.address, ())
                targets = sorted(options) if len(options) <= 4 else []
            for i, *_ in part:
                yield (i.address, f'frame/{pc}/{k}', head, end - i.address, prefix, admit,
                       (end - head, len(part)), targets if i is last else None)
                prefix += 1


def _proof(plan, u, v):
    if v in plan.ranges:
        return ('carry' if (u, v) in plan.carry else 'probe', plan.ranges[v])


def _flags(choices):
    # Flag tags depend on writer enumeration, not on guest semantics.
    return sorted((r.op, r.bits, r.carry) if r else ('eager',) for r in choices)


def _graph(graph, blocks):
    nodes = graph.nodes
    root = min(nodes[k].pc for k in graph.roots)
    start = min(n.pc for n in nodes)
    width = max(n.pc + n.size for n in nodes) - start
    incoming = [[] for _ in nodes]
    for v in graph.roots:
        incoming[v].append(None)
    for u, node in enumerate(nodes):
        for v in node.successors:
            incoming[v].append(u)

    stack = graph_offsets.plan(graph, blocks, arm.fuse)
    frame = graph_offsets.plan(graph, blocks, arm.fuse, frame=True)
    derived = graph_offsets.from_stack(graph, blocks, stack, frame)
    slots = {**stack.slots, **frame.slots}
    bank = graph_state.Bank(graph, blocks, stack.ranges, frame)
    flow = graph_flag_flow.Flow(graph, blocks, transfer=True)
    scalar = graph_scalar.plan(graph, blocks, {}, transfer=True)
    for v, node in enumerate(nodes):
        if not incoming[v]:
            raise ValueError('graph node without ingress')
        seq = blocks[node.pc]
        guards, operands = graph_grants.bind_node(
            v, seq, slots, partial(arm.bind, data=True), arm.fuse)
        checks, direct = graph_offsets.data_spans(seq, arm.fuse)
        first = min(direct, default=len(seq))
        base = list(_bindings(seq, guards, operands))
        fast = list(_bindings(seq, guards, direct, probes=checks)) if checks else []
        successors = [nodes[t].pc for t in node.successors]
        # Preserve the order of both selected successors and actual branch
        # arms. A CALL continuation is not a second immediate jump.
        i, _, edges, cc = seq[-1]
        target = (node.kind, successors, edges, cc, native_region.service_call(i))
        # Keep zero- and one-local records stable. Append the same pair
        # of fields when this graph has a second forwarded register.
        forwarded = ()
        for reg in scalar.regs:
            forwarded += (reg, bool(scalar.incoming[v] & (1 << reg)))
        for u in incoming[v]:
            source = 'entry' if u is None else nodes[u].pc
            kind = f'graph/{root}/{source}'
            have = 0 if u is None else bank.valid[u] | bank.writes[u][-1]
            proof = (('derived', derived[u, v]) if (u, v) in derived else _proof(frame, u, v))
            ingress = (_proof(stack, u, v), proof, bank.valid[v] & ~have, *(forwarded or (None, False)))
            admit = (start, width, node.steps, 'ordinary', ingress)
            for j, (i, *_) in enumerate(seq):
                state = (bank.mask(v, j), _flags(flow.states[v][j]), (v, j) in flow.writers)
                prefix = node.pc, node.pc + node.size - i.address, j, admit
                exit_plan = target if j + 1 == len(seq) else None
                if j >= first:
                    # A failed speculative proof retries only the suffix.
                    # Its prefix has already executed and must not run twice.
                    guard, operand = base[j]
                    if guard and j in direct:
                        # With data offsets enabled the failed group falls
                        # back to individual checked accesses, not a re-probe.
                        guard = ('if-offsets-disabled', guard)
                    yield i.address, kind + '/retry', *prefix, (guard, operand), exit_plan, state
                binding = (None, fast[j][1]) if j in direct else base[j]
                probes = [expr for _, expr in checks] if j == first else None
                yield i.address, kind, *prefix, binding, exit_plan, state, probes


def records(blocks, graphs, shortcuts, pages, compact, bridges=()):
    """Stream the large ordinary inventory. Sort only specialized copies."""
    predicted = {p for options in shortcuts.values() if len(options) > 4 for p in options}
    special = list(_frames(blocks, shortcuts, compact))
    for graph in graphs:
        special.extend(_graph(graph, blocks))
    special.extend(_ordinary(bridges, blocks, shortcuts, predicted, pages, (), bridge=True))
    special.sort(key=lambda row: row[:2])
    ordered = ((pc, blocks[pc]) for pc in sorted(blocks))
    yield from merge(_ordinary(ordered, blocks, shortcuts, predicted, pages, compact),
                     special, key=lambda row: row[:2])
