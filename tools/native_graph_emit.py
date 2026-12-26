"""Emit a bounded native CFG with shared scalar state and precise exits."""
from fex_regions_aot import LIMIT, X86_OP_MEM, X86_OP_REG, literal
from native_region import local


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
        return f'm.fixed_read({literal(addr)})'
    return None


def emit(graph, blocks, bind, lower, fuse, *, stack=False, offsets=None, prefixes=()):
    nodes = graph.nodes
    roots = [nodes[k].pc for k in graph.roots]
    copies, need = {}, {}
    labels = {node.pc: k for k, node in enumerate(nodes)}
    if prefixes:
        import graph_prefix
        if stack or offsets is None:
            raise ValueError('graph prefixes require graph offsets')
        costs, need = graph_prefix.execution((graph,), prefixes)
        copies = {path: j for j, path in enumerate(prefixes)}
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
    scalar = None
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
            import graph_scalar
            scalar = graph_scalar.plan(graph, blocks, offsets)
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
    yield '  uint16_t loaded = 0;'
    if scalar and scalar.reg is not None:
        yield '  uint64_t scalar;'
    yield '  uint64_t left = m.left, count = 0;'
    if copies:
        yield '  const uint64_t entry_budget = left;'
    yield '  auto save = [&](uint64_t pc, bool fault=false) __attribute__((always_inline)) {'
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

    # This is a code generation fact, never a runtime validity test.
    # A pending scalar is already dirty in loaded. Publish its bits before
    # every exit or helper that could observe or change the resident bank.
    pending = False

    def publish():
        return f'm.publish_scalar({scalar.reg}, scalar);'

    def finish(stmt):
        return '{ ' + publish() + ' ' + stmt + ' }' if pending else stmt

    def ingress(u, v, path):
        # Only a selected predecessor can enter a child copy. A divergent
        # edge resumes the canonical graph with the same proof and locals.
        child = path + (nodes[v].pc,) if path else ()
        if child in copies:
            reuse = event("reuses") + ' ' if (u, v) in carry else ''
            stmt = f'{reuse}goto X{copies[child]};'
        elif v not in ranges:
            stmt = f'goto L{v};'
        elif (u, v) in carry:
            stmt = f'{event("reuses")} goto L{v};'
        else:
            stmt = f'goto P{v};'
        if scalar and v in scalar.incoming:
            assert pending
            return stmt
        return finish(stmt)

    for k in graph.roots:
        root = nodes[k].pc
        dest = ingress(None, k, ())
        if root in need:
            dest = f'{{ if (left >= {need[root]}) goto X{copies[(root,)]}; {dest} }}'
        yield f'  if (m.pc == {literal(root)}) {dest}'
    yield '  return;'
    # Share the full lowering, including every guard and side exit. Each
    # copy has a unique history, so count and spent budget are constants.
    for path, k in ([((), k) for k in range(len(nodes))] +
                    [(p, labels[p[-1]]) for p in prefixes]):
        node = nodes[k]
        pc = literal(node.pc)
        seq = blocks[node.pc]
        edges = {nodes[z].pc: z for z in node.successors}
        if path and node.kind == 'ret':
            edges = dict(sorted(edges.items(), key=lambda item: copies.get(path + (item[0],), len(copies))))
        pending = scalar is not None and k in scalar.incoming

        def jump(target):
            if target in edges:
                return ingress(k, edges[target], path)
            tail = f'[[clang::musttail]] return b{target}(m);' if target in blocks else 'return;'
            return finish(f'save({literal(target)}); {tail}')

        resume = finish(f'save({pc}); {ordinary(node.pc)}')
        cancel = finish(f'return save({pc});')
        if path:
            yield f'X{copies[path]}: {{'
            parent = labels[path[-2]] if len(path) > 1 else None
            probe = k in ranges and (parent, k) not in carry
        else:
            probe = k in refresh
        if probe:
            low, width = ranges[k]
            if not path:
                yield f'P{k}:'
            yield f'  {event("probes")} if (count) {event("refreshes")}'
            yield f'  anchor = regs[4] + {literal(low)};'
            yield f'  proof = m.stack_ram<true, false>(anchor, {width});'
            yield f'  if (!proof) {{ {event("misses")} {resume} }}'
        if not path:
            yield f'L{k}: {{'
            yield f'  if (left < {len(seq)}) {{ {resume} }}'
        yield f'  if (std::atomic_ref(m.cancel).load(std::memory_order_relaxed)) {cancel}'
        if path:
            yield f'  m.record_entry({pc}); count = {len(path)}; // prefix'
        else:
            yield f'  m.record_entry({pc}); ++count;'
        removed = set()
        if stack or offsets is not None:
            guards, operands = graph_grants.bind_node(k, seq, slots, bind, fuse)
            if offsets is not None:
                removed = set(bind(seq, 'false')[0]) - guards.keys()
                for j, (i, *_) in enumerate(seq):
                    if j not in operands and (fixed := fixed_read(i)) is not None:
                        operands[j] = fixed
        else:
            guards, operands = bind(seq, 'false')
        for j, (i, body, out, cc) in enumerate(seq):
            refuse = f'return save({literal(i.address)}, true);'
            # A copy leaves left at its block-entry value until the final
            # instruction succeeds. A refusal charges just its completed prefix.
            if path and j:
                refuse = f'{{ left -= {j}; {refuse} }}'
            fault = finish(refuse)
            if j in removed:
                yield '  '+event('groups')
            if j in guards:
                key, expr = guards[j]
                yield f'  auto* const {key} = {expr}; if (!{key}) {fault}'
            yield '  {'
            access = None
            if scalar and scalar.reg is not None and i.mnemonic.startswith('v'):
                access = graph_scalar.move(i, body)
                if access is None and pending:
                    yield '    ' + publish()
                    pending = False
                    fault = refuse
            if access and access.reg == scalar.reg and (access.load or pending):
                addr = operands.get(j, access.address)
                if access.load:
                    # Failed reads leave the old scalar and dirty bits intact.
                    body = [f'if (!m.read({addr}, {access.width}, scalar)) return;',
                            f'loaded |= 1u << {access.reg};']
                    pending = True
                else:
                    body = [f'if (!m.write({addr}, {access.width}, scalar)) return;']
            elif j in operands:
                body, _, _ = lower(i, operands[j])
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
            if not path:
                yield '    --left;'
            if j+1 == len(seq):
                if path:
                    yield f'    left = entry_budget - {costs[path]};'
                if not out:
                    for t, z in edges.items():
                        dest = ingress(k, z, path)
                        if (k, z) in carry:
                            dest = '{ '+dest+' }'
                        yield f'    if (target == {literal(t)}) {dest}'
                    yield '    ' + finish('return save(target);')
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
