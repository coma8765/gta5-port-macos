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
    bp_ranges, bp_carry = {}, set()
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
            bp = graph_offsets.plan_bp(graph, blocks, fuse, offsets)
            bp_ranges, bp_carry = bp.ranges, bp.carry
            if slots.keys() & bp.slots.keys():
                raise ValueError('overlapping graph stack proofs')
            slots.update(bp.slots)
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
    # An edge may keep either pointer independently. External entry can
    # never carry either proof. Emit only the refresh paths actually used.
    def refresh(u, v):
        sp = v in ranges and (u, v) not in carry
        bp = v in bp_ranges and (u, v) not in bp_carry
        return ('P' if sp else '') + ('B' if bp else '')

    paths = [set() for _ in nodes]
    for v in graph.roots:
        paths[v].add(refresh(None, v))
    for u, node in enumerate(nodes):
        for v in node.successors:
            paths[v].add(refresh(u, v))
    if ranges:
        yield '  uint64_t anchor; uint8_t* proof;'
    if bp_ranges:
        yield '  uint64_t bp_anchor; uint8_t* bp_proof;'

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

    def ingress(u, v):
        reused = int((u, v) in carry) + int((u, v) in bp_carry)
        label = refresh(u, v) or 'L'
        stmt = (event('reuses') + ' ') * reused + f'goto {label}{v};'
        if scalar and v in scalar.incoming:
            assert pending
            return stmt
        return finish(stmt)

    for k in graph.roots:
        yield f'  if (m.pc == {literal(nodes[k].pc)}) {ingress(None, k)}'
    yield '  return;'
    for k, node in enumerate(nodes):
        pc = literal(node.pc)
        seq = blocks[node.pc]
        edges = {nodes[z].pc: z for z in node.successors}
        pending = scalar is not None and k in scalar.incoming

        def jump(target):
            if target in edges:
                return ingress(k, edges[target])
            tail = f'[[clang::musttail]] return b{target}(m);' if target in blocks else 'return;'
            return finish(f'save({literal(target)}); {tail}')

        resume = finish(f'save({pc}); {ordinary(node.pc)}')
        cancel = finish(f'return save({pc});')
        labels = sorted(paths[k] - {''})
        for label in labels:
            yield f'{label}{k}:'
            for kind in label:
                is_bp = kind == 'B'
                low, width = (bp_ranges if is_bp else ranges)[k]
                prefix = 'bp_' if is_bp else ''
                bank = 'true' if is_bp else 'false'
                yield f'  {event("probes")} if (count) {event("refreshes")}'
                yield f'  {prefix}anchor = regs[{5 if is_bp else 4}] + {literal(low)};'
                yield f'  {prefix}proof = m.stack_ram<true, {bank}>({prefix}anchor, {width});'
                yield f'  if (!{prefix}proof) {{ {event("misses")} {resume} }}'
            if label != labels[-1]:
                yield f'  goto L{k};'
        yield f'L{k}: {{'
        yield f'  if (left < {len(seq)}) {{ {resume} }}'
        yield f'  if (std::atomic_ref(m.cancel).load(std::memory_order_relaxed)) {cancel}'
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
            fault = finish(f'return save({literal(i.address)}, true);')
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
                    fault = f'return save({literal(i.address)}, true);'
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
            yield '    --left;'
            if j+1 == len(seq):
                if not out:
                    for t, z in edges.items():
                        dest = ingress(k, z)
                        if (k, z) in carry or (k, z) in bp_carry:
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
