"""Emit a bounded native CFG with shared scalar state and precise exits."""
import re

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


_IMPORT = '  uint64_t regs[16]; std::memcpy(regs, m.r, sizeof(regs));'
_EXPORT = '    std::memcpy(m.r, regs, sizeof(regs)); m.flags = flags;'
_SLOT = re.compile(r'\bregs\[([0-9]|1[0-5])\]')


def compact_bank(lines):
    """Restrict the two copies to the union of final graph-local operands.

    Leave the original indices intact. Even a write-only slot needs its old
    value for an early exit or a join reached without executing the write.
    """
    lines = list(lines)
    if lines.count(_IMPORT) != 1 or lines.count(_EXPORT) != 1:
        return lines
    first, last = lines.index(_IMPORT), lines.index(_EXPORT)
    if first >= last:
        return lines
    # Admission probes precede the bank. Inspect everything after them,
    # including stack proofs, implicit RSP updates and FP output references.
    body = '\n'.join(lines[first+1:last] + lines[last+1:])
    slots = sorted(set(map(int, _SLOT.findall(body))))
    if not slots or len(slots) == 16:
        return lines
    # TEST and AND combine two explicitly masked values. Ignore that one
    # binary operator when checking for a possible address escape.
    masked = r'\(regs\[[0-9]+\] & mask\((?:8|16|32|64)\)\)'
    checked = re.sub(masked + ' & ' + masked, '', body)
    if re.search(r'\bregs\b', _SLOT.sub('', body)) or re.search(r'&\s*\(*\s*regs\b', checked):
        return lines
    # Refuse alternate address-taking forms and explicit reference bindings.
    if re.search(r'\b(?:addressof|__builtin_addressof|ref|cref)\b|'
                 r'\b(?:auto|uint64_t)\s*&+\s*\w+\s*=\s*\(*\s*regs\b', body):
        return lines
    # Only known helpers can see Machine during the graph. None accesses
    # the backing GPRs. Tail transfers see the already published bank.
    body = re.sub(r'\breturn (?:b|ordinary|graph)[0-9]+\(m\);|Machine& m\b', '', body)
    body = re.sub(r'\bfp::(?:word|qword|load_qword|duplicate_qword|broadcast_ss|store|load|copy|'
                  r'packed|convert_ps|legacy_div|binary|root|compare|multiply_sd|fma_sd|widen|'
                  r'narrow|convert_signed|truncate_sd|rounded|select_ss|truncate_i64|truncate|'
                  r'xor_ps|insert|load_dword|vaesdec)(?:<[^>\n]+>)?\(m,', '', body)
    body = re.sub(r'\bm\.(?:blocks|cancel|commit|copy_vec|fixed_read|flags|left|links|load_vec|'
                  r'memory|modified|offset_event|operand|pc|publish_scalar|ram|read|record_entry|'
                  r'refuse|stack_ram|store_vec|write|xmm)\b', '', body)
    if re.search(r'\bm\b', body):
        return lines
    lines[first] = '  uint64_t regs[16];' + ''.join(f' regs[{k}] = m.r[{k}];' for k in slots)
    lines[last] = '   ' + ''.join(f' m.r[{k}] = regs[{k}];' for k in slots) + ' m.flags = flags;'
    return lines


def emit(graph, blocks, bind, lower, fuse, *, stack=False, offsets=None, lazy_flags=False,
         edge_accounting=False, compact_gprs=False):
    lines = _emit(graph, blocks, bind, lower, fuse, stack, offsets, lazy_flags,
                  edge_accounting, compact_gprs)
    yield from compact_bank(lines) if compact_gprs else lines


def _emit(graph, blocks, bind, lower, fuse, stack, offsets, lazy_flags, edge_accounting,
          compact_gprs):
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
    yield _IMPORT
    yield '  uint32_t flags = m.flags;'
    plan_flags = None
    if lazy_flags:
        import graph_flags
        plan_flags = graph_flags.plan(graph, blocks)
        if plan_flags.sources:
            yield from plan_flags.declarations()
    yield '  uint16_t loaded = 0;'
    if scalar and scalar.reg is not None:
        yield '  uint64_t scalar;'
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
    yield f'  auto save = [&](uint64_t pc{args}, bool fault=false) __attribute__((always_inline)) {{'
    yield _EXPORT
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
        if scalar and v in scalar.incoming:
            assert pending
        else:
            stmt = finish(stmt)
        return plan_flags.edge(u, v, stmt) if plan_flags else stmt

    for k in graph.roots:
        yield f'  if (m.pc == {literal(nodes[k].pc)}) {ingress(None, k)}'
    yield '  return;'
    for k, node in enumerate(nodes):
        pc = literal(node.pc)
        seq = blocks[node.pc]
        edges = {nodes[z].pc: z for z in node.successors}
        pending = scalar is not None and k in scalar.incoming
        steps, depth = distances[k] if distances else (0, 0)

        def save(target, done=None, *, fault=False):
            # A fault on the first instruction still counts the admission.
            # A rejected proof, short budget or cancellation does not.
            args = target
            if distances:
                args += f', credit - {steps + (done or 0)}, visits + {depth + (done is not None)}'
            if fault:
                args += ', true'
            return f'save({args});'

        def jump(target):
            if target in edges:
                return ingress(k, edges[target])
            tail = f'[[clang::musttail]] return b{target}(m);' if target in blocks else 'return;'
            stmt = finish(f'{save(literal(target), len(seq))} {tail}')
            return plan_flags.edge(k, None, stmt) if plan_flags else stmt

        resume = finish(f'{save(pc)} {ordinary(node.pc)}')
        cancel = finish(f'return {save(pc)}')
        recipe = plan_flags.sources.get(k) if plan_flags else None
        overwrite = plan_flags.targets.get(k, -1) if plan_flags else -1
        if overwrite >= 0:
            resume = plan_flags.exit(k, resume)
            cancel = plan_flags.exit(k, cancel)
        if k in refresh:
            low, width = ranges[k]
            yield f'P{k}:'
            # Nonzero minimum depth proves a previous block on every ingress.
            guard = '' if depth else ('if (visits) ' if distances else 'if (count) ')
            yield f'  {event("probes")} {guard}{event("refreshes")}'
            yield f'  anchor = regs[4] + {literal(low)};'
            yield f'  proof = m.stack_ram<true, false>(anchor, {width});'
            yield f'  if (!proof) {{ {event("misses")} {resume} }}'
        yield f'L{k}: {{'
        balance = 'credit' if distances else 'left'
        yield f'  if ({balance} < {steps + len(seq)}) {{ {resume} }}'
        yield f'  if (std::atomic_ref(m.cancel).load(std::memory_order_relaxed)) {cancel}'
        yield f'  m.record_entry({pc});' + ('' if distances else ' ++count;')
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
            # Byte validation alone cannot detect a stale helper body.
            # Accounting spans the whole graph. Deferred flags cover the
            # producer through the first overwrite on a selected successor.
            flag_range = j <= overwrite or (recipe and j >= len(seq)-2)
            if compact_gprs and (body, out, cc) != lower(i):
                raise ValueError('noncanonical graph GPR helper')
            if (distances or flag_range) and body != lower(i)[0]:
                policy = 'accounting' if distances else 'flag'
                raise ValueError(f'noncanonical graph {policy} helper')
            refusal = f'return {save(literal(i.address), j, fault=True)}'
            if j <= overwrite:
                refusal = plan_flags.exit(k, refusal)
            fault = finish(refusal)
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
                    fault = refusal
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
            if j < overwrite and not graph_flags.transparent(i, body):
                raise ValueError('changed instruction before graph flag overwrite')
            if recipe and j == len(seq)-2:
                if graph_flags.producer(i, body) != recipe:
                    raise ValueError('changed deferred flag producer')
                body = [line.replace('m.add(', 'deferred_add(').replace('m.logic(', 'deferred_logic(')
                        for line in body]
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
                # A fault may recover flags. Its helper does not belong to
                # the statement being annotated (which can be a declaration).
                line = local(line)
                inline = '[[clang::always_inline]] ' if 'integer::' in line else ''
                yield '    ' + inline + line.replace('return;', fault)
                if compare:
                    yield '    flags = m.flags;'
            if not distances:
                yield '    --left;'
            if j+1 == len(seq):
                if not out:
                    for t, z in edges.items():
                        dest = ingress(k, z)
                        if (k, z) in carry:
                            dest = '{ '+dest+' }'
                        yield f'    if (target == {literal(t)}) {dest}'
                    yield '    ' + finish('return ' + save('target', len(seq)))
                elif cc is not None:
                    test = recipe.condition(cc) if recipe else f'integer::cond(flags, {cc})'
                    yield f'    if ({test}) {{ {jump(out[0])} }}'
                    yield '    '+jump(out[1])
                else:
                    yield '    '+jump(out[0])
            yield '  }'
        yield '}'
    yield '}'
    for pc in roots:
        yield f'static PS5_ARM_BLOCK void b{pc}(Machine& m) {{ [[clang::musttail]] return {name}(m); }}'
