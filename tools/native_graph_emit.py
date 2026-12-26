"""Emit a bounded native CFG with shared scalar state and precise exits."""
from fex_regions_aot import LIMIT, REG, X86_OP_IMM, X86_OP_MEM, X86_OP_REG, literal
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


def stack_reloads(seq, k, plan, operands, lower):
    """Map exact integer reloads to their defining MOV within one L block."""
    import graph_scalar
    live, stores, loads = {}, {}, {}

    def invalidate(offset, width):
        # Keep only disjoint slots within this one checked host allocation.
        for d, w in tuple(live):
            if offset < d+w and d < offset+width:
                del live[d, w]

    for j, (i, body, _, _) in enumerate(seq):
        op = i.mnemonic
        if op in ('nop', 'lea', 'mov', 'add', 'sub', 'cmp', 'test', 'and', 'or', 'xor'):
            if op == 'lea' or not any(a.type == X86_OP_MEM for a in i.operands):
                continue
        key = k, j
        if key not in plan.layout or operands.get(j) != plan.slots[key]:
            live.clear()
            continue
        offset, width = slot = plan.layout[key]
        # A checked narrow XMM read changes only the private register bank.
        vector = graph_scalar.move(i, body)
        if vector and vector.load and vector.width == width:
            invalidate(offset, width)
            continue
        if op != 'mov' or width not in (1, 2, 4, 8):
            live.clear()
            continue
        dst, src = i.operands
        addr = operands[j]
        bound, _, _ = lower(i, addr)
        if dst.type == X86_OP_MEM and dst.size == width:
            if src.type == X86_OP_REG and src.size == width:
                value = f'(m.r[{REG[i.reg_name(src.reg)]}] & mask({8*width}))'
            elif src.type == X86_OP_IMM:
                value = literal(src.imm)
            else:
                live.clear()
                continue
            if bound == [f'if (!m.write({addr}, {width}, {value})) return;']:
                invalidate(offset, width)
                live[slot] = j
                stores[j] = f'const uint64_t spill{j} = uint{8*width}_t({local(value)});'
                continue
        elif (src.type == X86_OP_MEM and src.size == width and dst.type == X86_OP_REG
              and dst.size == width and len(bound) == 2
              and bound[0] == f'uint64_t value; if (!m.read({addr}, {width}, value)) return;'):
            if slot in live:
                loads[j] = live[slot]
            else:
                invalidate(offset, width)
            continue
        live.clear()
    return {n: stores[n] for n in loads.values()}, loads


def emit(graph, blocks, bind, lower, fuse, *, stack=False, offsets=None, stack_forward=False):
    if stack_forward and offsets is None:
        raise ValueError('stack forwarding requires graph offsets')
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

    def ingress(u, v):
        if v not in ranges:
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
        if k in refresh:
            low, width = ranges[k]
            yield f'P{k}:'
            yield f'  {event("probes")} if (count) {event("refreshes")}'
            yield f'  anchor = regs[4] + {literal(low)};'
            yield f'  proof = m.stack_ram<true, false>(anchor, {width});'
            yield f'  if (!proof) {{ {event("misses")} {resume} }}'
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
        captures, reloads = stack_reloads(seq, k, plan, operands, lower) if stack_forward else ({}, {})
        for j, (i, body, out, cc) in enumerate(seq):
            fault = finish(f'return save({literal(i.address)}, true);')
            if j in removed:
                yield '  '+event('groups')
            if j in guards:
                key, expr = guards[j]
                yield f'  auto* const {key} = {expr}; if (!{key}) {fault}'
            if j in captures:
                yield '  ' + captures[j]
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
                if j in reloads:
                    body = [f'const uint64_t value = spill{reloads[j]};', *body[1:]]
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
