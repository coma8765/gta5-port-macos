"""Emit a bounded native CFG with shared scalar state and precise exits."""
from collections import Counter
from functools import partial

from fex_regions_aot import LIMIT, RETURNS, X86_OP_MEM, X86_OP_REG, literal
from native_region import block_name, call_event, indirect_exit, inventory_marker, local, tail


def fixed_read(i):
    """Specialize the address operand of an already admitted move."""
    if i.mnemonic not in ('mov', 'vmovss', 'vmovsd') or i.addr_size != 8 or len(i.operands) != 2:
        return None
    dst, src = i.operands
    if dst.type != X86_OP_REG or src.type != X86_OP_MEM or src.size not in (4, 8):
        return None
    mem = src.mem
    if mem.segment or mem.index or not mem.base or i.reg_name(mem.base) != 'rip':
        return None
    addr = i.address + i.size + mem.disp
    if 0 <= addr <= LIMIT - src.size and addr % 4096 <= 4096 - src.size:
        return addr
    return None


def fixed_pages(graphs, blocks, hits):
    """Rank pages by fixed operand frequency. Only a runtime check grants access."""
    incoming, outgoing, score = Counter(), Counter(), Counter()
    for (u, v), weight in hits.items():
        outgoing[u] += weight
        incoming[v] += weight
    for graph in graphs:
        for node in graph.nodes:
            for i, *_ in blocks[node.pc]:
                addr = fixed_read(i)
                if addr is not None:
                    score[addr - addr % 4096] += max(1, incoming[node.pc], outgoing[node.pc])
    return sorted(score, key=lambda page: (-score[page], page))[:8]


def ordinary_pages(pages, graphs, blocks, hits):
    """Keep every graph slot. Rank unused capacity by ordinary hot edges."""
    graph_pcs = {node.pc for graph in graphs for node in graph.nodes}
    incoming, outgoing, score = Counter(), Counter(), Counter()
    for (u, v), weight in hits.items():
        outgoing[u] += weight
        incoming[v] += weight
    for pc in (incoming.keys() | outgoing.keys()) - graph_pcs:
        for i, *_ in blocks.get(pc, ()):
            addr = fixed_read(i)
            if addr is not None and (base := addr & ~4095) not in pages:
                score[base] += max(incoming[pc], outgoing[pc])
    return pages + sorted(score, key=lambda page: (-score[page], page))[:8-len(pages)]


def emit(graph, blocks, bind, lower, fuse, *, ordinal=1, object_study=False, arm_runtime=False, compiled_services=False, dispatch_stats=False, stack=False, offsets=None, lazy_flags=False,
         edge_accounting=False, flag_flow=False, frame_offsets=False, data_offsets=False, state_transfer=False, linkage="static ", call_events=False, block=block_name):
    if data_offsets:
        if offsets is None:
            raise ValueError('data offsets require graph offsets')
        bind = partial(bind, data=True)
    if frame_offsets and offsets is None:
        raise ValueError('frame offsets require graph offsets')
    nodes = graph.nodes
    roots = [nodes[k].pc for k in graph.roots]
    name = f'graph{roots[0]}'
    for pc in roots:
        yield f'{linkage}PS5_ARM_BLOCK void ordinary{pc}(Machine&);'

    def ordinary(pc):
        target = f'ordinary{pc}' if pc in roots else block(pc)
        return f'[[clang::musttail]] return {target}(m);'

    # A conservative stop/service overlap only declines the graph. No
    # fallback may re-enter this wrapper without advancing the guest.
    start = min(v.pc for v in nodes)
    width = max(v.pc + v.size for v in nodes) - start
    yield f'static PS5_ARM_BLOCK void {name}(Machine& m) {{'
    yield f'  bool admit = m.stop - {literal(start)} >= {width} && m.service - {literal(start)} >= {width};'
    probes, slots = [], {}
    ranges, carry = {}, set()
    frame, derived = None, {}
    frame_misses = set()
    object_probes, object_carry, object_slots = {}, set(), {}
    scalars = {}
    incoming = (0,) * len(nodes)
    if stack or offsets is not None:
        import graph_grants
        if offsets is None:
            probes, slots = graph_grants.grants(graph, blocks, fuse)
        else:
            import graph_offsets
            if stack:
                raise ValueError('select only one graph stack policy')
            plan = graph_offsets.plan(graph, blocks, fuse, offsets)
            ranges, carry, slots = plan.ranges, plan.carry, plan.slots
            if object_study and data_offsets:
                object_probes, object_carry, object_slots = graph_offsets.object_spans(
                    graph, blocks, fuse, offsets, plan)
            if frame_offsets:
                frame = graph_offsets.plan(graph, blocks, fuse, offsets, frame=True)
                if slots.keys() & frame.slots.keys():
                    raise ValueError('conflicting graph stack proofs')
                slots = {**slots, **frame.slots}
                derived = graph_offsets.from_stack(graph, blocks, plan, frame)
                # A separate miss label preserves the target's accounting,
                # deferred flags and pending scalar before ordinary resume.
                for u in (None, *range(len(nodes))):
                    for v in (graph.roots if u is None else nodes[u].successors):
                        if v in frame.ranges and (u, v) not in frame.carry and (u, v) not in derived:
                            frame_misses.add(v)
            import graph_scalar
            scalar = graph_scalar.plan(graph, blocks, offsets, transfer=state_transfer)
            scalars = dict(zip(scalar.regs, ('scalar', 'scalar1')))
            incoming = scalar.incoming
    for key, expr in probes:
        yield f'  const auto entry{key[-1]} = m.r[{key[-1]}];'
        yield f'  auto* const {key} = admit ? {expr} : nullptr;'
        yield f'  admit &= {key} != nullptr;'
    yield '  if (!admit) {'
    for pc in roots:
        yield f'    if (m.pc == {literal(pc)}) {{ {ordinary(pc)} }}'
    yield '    return;'
    yield '  }'
    bank = None
    if state_transfer:
        import graph_state
        bank = graph_state.Bank(graph, blocks, ranges, frame)
        yield '  [[maybe_unused]] uint64_t regs[16];'
    else:
        yield '  uint64_t regs[16]; std::memcpy(regs, m.r, sizeof(regs));'
    yield '  uint32_t flags = m.flags;'
    plan_flags = flow = None
    if state_transfer or flag_flow:
        import graph_flag_flow
        plan_flags = flow = graph_flag_flow.Flow(graph, blocks, transfer=state_transfer)
        if flow.writers:
            yield from flow.declarations()
    elif lazy_flags:
        import graph_flags
        plan_flags = graph_flags.plan(graph, blocks)
        if plan_flags.sources:
            yield from plan_flags.declarations()
    yield '  uint16_t loaded = 0;'
    for var in scalars.values():
        yield f'  uint64_t {var};'
    # At label k, actual left = credit - steps[k] and count = visits + depth[k].
    # All external roots have both distances zero. Keep exact per-node guards.
    distances = None
    if edge_accounting:
        import native_graph
        distances = native_graph.distances(graph)
    if distances:
        yield '  uint64_t credit = m.left, visits = 0;'
        args = ', uint64_t left, uint64_t count'
    else:
        yield '  uint64_t left = m.left, count = 0;'
        args = ''
    if bank:
        args += ', [[maybe_unused]] uint16_t dirty'
    yield f'  auto save = [&](uint64_t pc{args}, bool fault=false) __attribute__((always_inline)) {{'
    if bank:
        yield from bank.publish()
        yield '    m.flags = flags;'
    else:
        yield '    std::memcpy(m.r, regs, sizeof(regs)); m.flags = flags;'
    yield '    m.modified |= loaded;'
    yield '    if (m.links && count) {'
    yield '      ++m.links->regions; m.links->region_blocks += count;'
    yield '      m.links->region_charges += m.left - left;'
    if dispatch_stats:
        yield '      ++m.links->transfers.graph_entries; m.links->transfers.graph_charges += m.left - left;'
    yield '    }'
    yield '    m.blocks += count;'
    yield '    if (fault) m.refuse(pc, left); else m.commit(pc, left);'
    yield '  };'
    # The checked pointer is live only between compatible nodes. Every
    # external ingress and incompatible internal edge goes through P.
    refresh = set(graph.roots)
    refresh.update(v for u, node in enumerate(nodes) for v in node.successors if (u, v) not in carry)
    refresh.intersection_update(ranges)
    if ranges:
        yield '  uint64_t anchor; uint8_t* proof;'
    if frame and frame.ranges:
        yield '  uint64_t frame_anchor; uint8_t* frame_proof;'

    if object_slots:
        yield '  uint8_t* object;'
    inherited = {v for _, v in object_carry}
    specialized = False

    def event(field):
        return f'm.offset_event<&Dispatcher::Links::offset_{field}>();'

    # This is a code generation fact, never a runtime validity test.
    # A pending scalar is already dirty in loaded. Publish its bits before
    # every exit or helper that could observe or change the resident bank.
    pending = 0

    def publish(mask):
        return ' '.join(f'm.publish_scalar({reg}, {var});'
                        for reg, var in scalars.items() if mask & (1 << reg))

    def finish(stmt, keep=0):
        if keep & ~pending:
            raise ValueError('missing graph scalar on incoming edge')
        flush = pending & ~keep
        return '{ ' + publish(flush) + ' ' + stmt + ' }' if flush else stmt

    def ingress(u, v):
        label = 'X' if specialized and (u, v) in object_carry else 'L'
        if v not in ranges:
            stmt = f'goto {label}{v};'
        elif (u, v) in carry:
            stmt = f'{event("reuses")} goto {label}{v};'
        else:
            stmt = f'goto P{v};'
        if frame and v in frame.ranges:
            if (u, v) in frame.carry:
                setup = event('reuses')
            elif (u, v) in derived:
                # Bind before P can overwrite the predecessor's RSP grant.
                off = derived[u, v]
                setup = (f'{event("reuses")} frame_anchor = anchor + {literal(off)}; '
                         f'frame_proof = proof + {off};')
            else:
                # Use the live value after all preceding guest writes and
                # POPs. A failed speculative RW grant has no guest effect.
                low, width = frame.ranges[v]
                count = event('probes') + (event('refreshes') if u is not None else '')
                setup = (f'{count} frame_anchor = regs[5] + {literal(low)}; '
                         f'frame_proof = m.stack_ram<true, true>(frame_anchor, {width}); '
                         f'if (!frame_proof) goto F{v};')
            stmt = '{ ' + setup + ' ' + stmt + ' }'
        if distances and u is not None:
            # Shortest distances make both differences nonnegative. A full
            # retirement guarantees credit >= steps[u] + nodes[u].steps.
            # Thus credit can only decrease, even at UINT64_MAX or on a loop.
            debit = distances[u][0] + nodes[u].steps - distances[v][0]
            increment = distances[u][1] + 1 - distances[v][1]
            if debit < 0 or increment < 0:
                raise ValueError('invalid graph accounting distance')
            if debit or increment:
                adjust = f'credit -= {debit}; ' if debit else ''
                if increment:
                    adjust += f'visits += {increment}; '
                stmt = '{ ' + adjust + stmt + ' }'
        stmt = finish(stmt, incoming[v])
        if dispatch_stats and u is not None:
            stmt = '{ if (m.links) { ++m.links->local; ++m.links->transfers.graph_local; } ' + stmt + ' }'
        if bank:
            stmt = bank.edge(u, v, stmt)
        return plan_flags.edge(u, v, stmt) if plan_flags else stmt

    for k in graph.roots:
        yield f'  if (m.pc == {literal(nodes[k].pc)}) {ingress(None, k)}'
    yield '  return;'

    def variants():
        # Clone just the suffix from the first use. Prefix side effects,
        # cancellation, accounting and scalar state belong to both paths.
        for k, node in enumerate(nodes):
            checks, direct = (graph_offsets.data_spans(blocks[node.pc], fuse)
                              if data_offsets else ([], {}))
            if checks:
                yield k, node, checks, direct, False, False
            yield k, node, (), direct, bool(checks), False
            if k in object_slots:
                yield k, node, (), object_slots[k], False, True

    for k, node, checks, direct, retry, specialized in variants():
        pc = literal(node.pc)
        seq = blocks[node.pc]
        edges = {nodes[z].pc: z for z in node.successors}
        pending = incoming[k]
        steps, depth = distances[k] if distances else (0, 0)

        def save(target, done=None, *, fault=False):
            # A fault on the first instruction still counts the admission.
            # A rejected proof, short budget or cancellation does not.
            args = target
            if distances:
                args += f', credit - {steps + (done or 0)}, visits + {depth + (done is not None)}'
            if bank:
                args += f', {bank.mask(k, done or 0)}'
            if fault:
                args += ', true'
            return f'save({args});'

        def jump(target):
            if target in edges:
                return ingress(k, edges[target])
            link = tail(block(target) if target in blocks else None, dispatch_stats)
            stmt = finish(f'{save(literal(target), len(seq))} {link}')
            return plan_flags.edge(k, None, stmt) if plan_flags else stmt

        resume = finish(f'{save(pc)} {ordinary(node.pc)}')
        cancel = finish(f'return {save(pc)}')
        recipe, overwrite = None, -1
        if flow:
            resume = flow.recover(flow.incoming[k], resume)
            cancel = flow.recover(flow.incoming[k], cancel)
            if seq[-1][3] is not None:
                recipe = flow.condition(k)
        elif plan_flags:
            recipe = plan_flags.sources.get(k)
            overwrite = plan_flags.targets.get(k, -1)
        if overwrite >= 0:
            resume = plan_flags.exit(k, resume)
            cancel = plan_flags.exit(k, cancel)
        if not retry and not specialized and k in frame_misses:
            yield f'F{k}: {{ {event("misses")} {resume} }}'
        if not retry and not specialized and k in refresh:
            low, width = ranges[k]
            yield f'P{k}:'
            # Nonzero minimum depth proves a previous block on every ingress.
            guard = '' if depth else ('if (visits) ' if distances else 'if (count) ')
            yield f'  {event("probes")} {guard}{event("refreshes")}'
            yield f'  anchor = regs[4] + {literal(low)};'
            yield f'  proof = m.stack_ram<true, false>(anchor, {width});'
            yield f'  if (!proof) {{ {event("misses")} {resume} }}'
        first = min(direct, default=-1)
        if retry:
            yield f'R{k}:'
            pending = prefix_pending
        else:
            # An admitted predecessor still owes the destination budget
            # and cancellation checks. Only the proof itself is reused.
            if not specialized or k in inherited:
                label = 'X' if specialized else 'L'
                yield f'{label}{k}: {{'
                balance = 'credit' if distances else 'left'
                yield f'  if ({balance} < {steps + len(seq)}) {{ {resume} }}'
                yield f'  if (std::atomic_ref(m.cancel).load(std::memory_order_relaxed)) {cancel}'
            else:
                yield '{'
            if k in object_probes:
                if specialized:
                    yield f'D{k}:'
                else:
                    yield f'  if (Machine::object_study && (object = {object_probes[k]})) goto D{k};'
            yield f'  m.record_entry({pc});' + ('' if distances else ' ++count;')
        removed = set()
        if stack or offsets is not None:
            guards, operands = graph_grants.bind_node(k, seq, slots, bind, fuse)
            if offsets is not None:
                removed = set(bind(seq, 'false')[0]) - guards.keys()
                for j, (i, *_) in enumerate(seq):
                    if j not in operands and (fixed := fixed_read(i)) is not None:
                        operands[j] = f'm.fixed_read<{literal(fixed)}>()'
        else:
            guards, operands = bind(seq, 'false')
        if checks or specialized:
            for j, expr in direct.items():
                guards.pop(j, None)
                operands[j] = expr
        for j, (i, body, out, cc) in enumerate(seq):
            if retry and j < first:
                continue
            if checks and j == first:
                prefix_pending = pending
                yield '  if (m.data_offsets) {'
                for host, expr in checks:
                    yield f'  auto* const {host} = {expr}; if (!{host}) goto R{k};'
            # Byte validation alone cannot detect a stale helper body.
            # Flow and accounting can span the entire graph. The simpler
            # policy only needs the selected producer and overwrite range.
            flag_range = flow or j <= overwrite or (recipe and j >= len(seq)-2)
            if (distances or flag_range or frame_offsets or data_offsets) and body != lower(i)[0]:
                policy = 'accounting' if distances else 'flag' if flag_range else 'frame' if frame_offsets else 'data'
                raise ValueError(f'noncanonical graph {policy} helper')
            refusal = f'return {save(literal(i.address), j, fault=True)}'
            if flow:
                refusal = flow.recover(flow.states[k][j], refusal)
            elif j <= overwrite:
                refusal = plan_flags.exit(k, refusal)
            fault = finish(refusal)
            if j in removed:
                yield '  '+event('groups')
            if j in guards:
                key, expr = guards[j]
                # When enabled, failed fused probes retry each operand in
                # program order. Never drop a store before a later failure.
                refuse = ' && !m.data_offsets' if expr.startswith('m.affine_ram<') else ''
                if retry and j in direct:
                    expr = 'm.data_offsets ? nullptr : ' + expr
                yield f'  auto* const {key} = {expr}; if (!{key}{refuse}) {fault}'
            yield '  {'
            if data_offsets and j not in operands:
                yield from inventory_marker(i, ordinal)
            access = None
            if scalars and graph_scalar.vector_instruction(i):
                access = graph_scalar.move(i, body)
                if access is None and pending:
                    flush = pending & graph_scalar.barrier(i, body, state_transfer)
                    if flush:
                        yield '    ' + publish(flush)
                        pending &= ~flush
                        fault = finish(refusal)
            operand = operands.get(j)
            if access and access.reg in scalars and (access.load or pending & (1 << access.reg)):
                var = scalars[access.reg]
                addr = operand or access.address
                operand = None  # Forwarding replaces the entire recognized move.
                if access.load:
                    # Failed reads leave the old scalar and dirty bits intact.
                    body = [f'if (!m.read<{access.width}>({addr}, {var})) return;',
                            f'loaded |= 1u << {access.reg};']
                    pending |= 1 << access.reg
                else:
                    body = [f'if (!m.write<{access.width}>({addr}, {var})) return;']
            elif operand is not None:
                body, _, _ = lower(i, operand)
            if bank:
                guard = guards[j][1] if j in guards else ''
                graph_state.check_binding(i, seq[j][1], body, guard, operand)
            if flow:
                flow.check(k, j, i, body, cc)
                defer = (k, j) in flow.writers
            else:
                if j < overwrite and not graph_flags.transparent(i, body):
                    raise ValueError('changed instruction before graph flag overwrite')
                defer = recipe and j == len(seq)-2
                if defer and graph_flags.producer(i, body) != recipe:
                    raise ValueError('changed deferred flag producer')
            if defer:
                body = [line.replace('m.add(', 'deferred_add(').replace('m.logic(', 'deferred_logic(')
                        for line in body]
            for line in body:
                # Both predicted and unexpected returns read the real
                # guest word. Only proven local destinations skip text().
                if i.mnemonic in RETURNS and edges:
                    other = ' && '.join(f'target != {literal(t)}' for t in edges)
                    line = line.replace('!m.memory.text(target)', f'({other} && !m.memory.text(target))')
                # Narrow loads can accumulate dirty bits in a graph-local
                # value. All faults and edge exits merge them in save().
                if line.startswith('if (!m.load_vec<'):
                    line = line.replace('>(', '>(loaded, ', 1)
                compare = 'fp::compare(' in line
                if compare:
                    yield '    m.flags = flags;'
                # A fault may recover flags. Its helper does not belong to
                # the statement being annotated (which can be a declaration).
                line = local(line)
                inline = '[[clang::always_inline]] ' if 'integer::' in line else ''
                yield '    ' + inline + line.replace('return;', fault)
                if compare:
                    yield '    flags = m.flags;'
            if call_events and i.mnemonic == 'call':
                yield '    ' + call_event(out)
            if not distances:
                yield '    --left;'
            if j+1 == len(seq):
                if not out:
                    for t, z in edges.items():
                        dest = ingress(k, z)
                        if (k, z) in carry:
                            dest = '{ '+dest+' }'
                        yield f'    if (target == {literal(t)}) {dest}'
                    unknown = finish(indirect_exit(i, save('target', len(seq)), compiled_services, dispatch_stats))
                    yield '    ' + (flow.edge(k, None, unknown) if flow else unknown)
                elif cc is not None:
                    test = recipe.condition(cc) if recipe else f'integer::cond(flags, {cc})'
                    yield f'    if ({test}) {{ {jump(out[0])} }}'
                    yield '    '+jump(out[1])
                else:
                    yield '    '+jump(out[0])
            yield '  }'
        yield '}'
    yield '}'
    # Every external edge, including a direct tail call or a predicted RET,
    # targets b<pc>. A checked caller must enter its exact ordinary block.
    for pc in roots:
        fallback = f'if (!m.owned) {{ {ordinary(pc)} }} ' if arm_runtime else ''
        yield f'{linkage}PS5_ARM_BLOCK void {block(pc)}(Machine& m) {{ {fallback}[[clang::musttail]] return {name}(m); }}'
