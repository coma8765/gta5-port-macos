"""Emit a bounded native CFG with shared scalar state and precise exits."""
from fex_regions_aot import X86_OP_IMM, X86_OP_REG, literal
from native_region import local


# These transfers may exit before completion but do not consume or write
# arithmetic flags. Materialize before all unlisted operations, including
# conditional branches, read/modify/write flags and unknown helpers.
FLAG_NEUTRAL = frozenset((
    'mov', 'movabs', 'movsx', 'movsxd', 'movzx', 'lea', 'nop',
    'push', 'pop', 'call', 'ret', 'jmp',
    'vmovss', 'vmovsd', 'vmovaps', 'vmovups', 'vmovlpd', 'vmovlps',
))


def stack_delta(i):
    if i.mnemonic not in ('add', 'sub') or len(i.operands) != 2:
        return 0
    dst, src = i.operands
    if (dst.type != X86_OP_REG or dst.size != 8 or i.reg_name(dst.reg) != 'rsp' or
            src.type != X86_OP_IMM or not 0 < src.imm < 1 << 31):
        return 0
    return src.imm if i.mnemonic == 'add' else -src.imm


def emit(graph, blocks, bind, lower, fuse, *, stack=False, offsets=None):
    nodes = graph.nodes
    roots = [nodes[k].pc for k in graph.roots]
    name = f'graph{roots[0]}'
    for pc in roots:
        yield f'static PS5_ARM_BLOCK void ordinary{pc}(Machine&);'

    def ordinary(pc):
        target = 'ordinary' if pc in roots else 'b'
        return f'[[clang::musttail]] return {target}{pc}(m);'

    # A conservative stop/service overlap only declines the graph. No
    # fallback may re-enter this wrapper without advancing the guest.
    start = min(v.pc for v in nodes)
    width = max(v.pc + v.size for v in nodes) - start
    yield f'static PS5_ARM_BLOCK void {name}(Machine& m) {{'
    yield f'  bool admit = m.stop - {literal(start)} >= {width} && m.service - {literal(start)} >= {width};'
    probes, slots = [], {}
    ranges, carry = {}, set()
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
    for key, expr in probes:
        yield f'  const auto entry{key[-1]} = m.r[{key[-1]}];'
        yield f'  auto* const {key} = admit ? {expr} : nullptr;'
        yield f'  admit &= {key} != nullptr;'
    yield '  if (!admit) {'
    for pc in roots:
        yield f'    if (m.pc == {literal(pc)}) {{ {ordinary(pc)} }}'
    yield '    return;'
    yield '  }'
    # Every ingress initializes the same local bank. A join can see
    # different dirty registers on each predecessor, including back edges.
    yield '  uint64_t regs[16]; std::memcpy(regs, m.r, sizeof(regs));'
    yield '  uint32_t flags = m.flags;'
    deferred = any(stack_delta(i) for v in nodes for i, *_ in blocks[v.pc])
    if deferred:
        # Save the old operand, not a pointer into the evolving stack.
        # Zero means the local flags are current. Only positive immediates
        # qualify, so the sign uniquely encodes ADD versus SUB.
        yield '  uint64_t prior_sp = 0; int32_t pending_delta = 0;'
        yield '  auto flush_sp = [&]() __attribute__((always_inline)) {'
        yield '    if (pending_delta) {'
        yield '      const bool sub = pending_delta < 0;'
        yield '      const auto amount = sub ? -pending_delta : pending_delta;'
        yield '      integer::add(flags, prior_sp, amount, 64, sub);'
        yield '      pending_delta = 0;'
        yield '    }'
        yield '  };'
    yield '  uint16_t loaded = 0;'
    yield '  uint64_t left = m.left, count = 0;'
    yield '  auto save = [&](uint64_t pc, bool fault=false) __attribute__((always_inline)) {'
    if deferred:
        yield '    flush_sp();'
    yield '    std::memcpy(m.r, regs, sizeof(regs)); m.flags = flags;'
    yield '    m.modified |= loaded;'
    yield '    if (m.links && count) {'
    yield '      ++m.links->regions; m.links->region_blocks += count;'
    yield '      m.links->region_charges += m.left - left;'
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

    def event(field):
        return f'm.offset_event<&Dispatcher::Links::offset_{field}>();'

    def ingress(u, v):
        if v not in ranges:
            return f'goto L{v};'
        if (u, v) in carry:
            return f'{event("reuses")} goto L{v};'
        return f'goto P{v};'

    for k in graph.roots:
        yield f'  if (m.pc == {literal(nodes[k].pc)}) {ingress(None, k)}'
    yield '  return;'
    for k, node in enumerate(nodes):
        pc = literal(node.pc)
        seq = blocks[node.pc]
        edges = {nodes[z].pc: z for z in node.successors}

        def jump(target):
            if target in edges:
                return ingress(k, edges[target])
            tail = f'[[clang::musttail]] return b{target}(m);' if target in blocks else 'return;'
            return f'save({literal(target)}); {tail}'

        if k in refresh:
            low, width = ranges[k]
            yield f'P{k}:'
            yield f'  {event("probes")} if (count) {event("refreshes")}'
            yield f'  anchor = regs[4] + {literal(low)};'
            yield f'  proof = m.stack_ram<true, false>(anchor, {width});'
            yield f'  if (!proof) {{ {event("misses")} save({pc}); {ordinary(node.pc)} }}'
        yield f'L{k}: {{'
        yield f'  if (left < {len(seq)}) {{ save({pc}); {ordinary(node.pc)} }}'
        yield f'  if (std::atomic_ref(m.cancel).load(std::memory_order_relaxed)) return save({pc});'
        yield f'  m.record_entry({pc}); ++count;'
        removed = set()
        if stack or offsets is not None:
            guards, operands = graph_grants.bind_node(k, seq, slots, bind, fuse)
            if offsets is not None:
                removed = set(bind(seq, 'false')[0]) - guards.keys()
        else:
            guards, operands = bind(seq, 'false')
        for j, (i, body, out, cc) in enumerate(seq):
            fault = f'return save({literal(i.address)}, true);'
            if j in removed:
                yield '  '+event('groups')
            if j in guards:
                key, expr = guards[j]
                yield f'  auto* const {key} = {expr}; if (!{key}) {fault}'
            if j in operands:
                body, _, _ = lower(i, operands[j])
            yield '  {'
            # All dynamic faults call save(), including operand faults
            # before a later ADD/SUB/CMP has produced replacement flags.
            delta = stack_delta(i) if deferred else 0
            overwrite = i.mnemonic in ('add', 'sub', 'cmp')
            if delta:
                yield f'    prior_sp = regs[4]; pending_delta = {delta};'
                yield f'    regs[4] += {literal(delta)};'
                body = ()
            elif deferred and not overwrite and i.mnemonic not in FLAG_NEUTRAL:
                yield '    flush_sp();'
            for line in body:
                # Both predicted and unexpected returns read the real
                # guest word. Only proven local destinations skip text().
                if i.mnemonic == 'ret' and edges:
                    other = ' && '.join(f'target != {literal(t)}' for t in edges)
                    line = line.replace('!m.memory.text(target)', f'({other} && !m.memory.text(target))')
                # Narrow loads can accumulate dirty bits in a graph-local
                # value. All faults and edge exits merge them in save().
                if line.startswith('if (!m.load_vec<'):
                    line = line.replace('>(', '>(loaded, ', 1)
                compare = 'fp::compare(' in line
                if compare:
                    yield '    m.flags = flags;'
                line = local(line).replace('return;', fault)
                yield '    ' + ('[[clang::always_inline]] ' if 'integer::' in line else '') + line
                if compare:
                    yield '    flags = m.flags;'
            if deferred and overwrite and not delta:
                yield '    pending_delta = 0;'
            yield '    --left;'
            if j+1 == len(seq):
                if not out:
                    for t, z in edges.items():
                        dest = ingress(k, z)
                        if (k, z) in carry:
                            dest = '{ '+dest+' }'
                        yield f'    if (target == {literal(t)}) {dest}'
                    yield '    return save(target);'
                elif cc is not None:
                    yield f'    if (integer::cond(flags, {cc})) {{ {jump(out[0])} }}'
                    yield '    '+jump(out[1])
                else:
                    yield '    '+jump(out[0])
            yield '  }'
        yield '}'
    yield '}'
    for pc in roots:
        yield f'static PS5_ARM_BLOCK void b{pc}(Machine& m) {{ [[clang::musttail]] return {name}(m); }}'
