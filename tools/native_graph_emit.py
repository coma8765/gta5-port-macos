"""Emit a bounded native CFG with shared scalar state and precise exits."""
from fex_regions_aot import literal
from native_region import local


def emit(graph, blocks, bind, lower, fuse, *, stack=False):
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
    if stack:
        import graph_grants
        probes, slots = graph_grants.grants(graph, blocks, fuse)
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
    yield '  uint64_t left = m.left, count = 0;'
    yield '  auto save = [&](uint64_t pc, bool fault=false) __attribute__((always_inline)) {'
    yield '    std::memcpy(m.r, regs, sizeof(regs)); m.flags = flags;'
    yield '    if (m.links && count) {'
    yield '      ++m.links->regions; m.links->region_blocks += count;'
    yield '      m.links->region_charges += m.left - left;'
    yield '    }'
    yield '    m.blocks += count;'
    yield '    if (fault) m.refuse(pc, left); else m.commit(pc, left);'
    yield '  };'
    for k in graph.roots:
        yield f'  if (m.pc == {literal(nodes[k].pc)}) goto L{k};'
    yield '  return;'
    for k, node in enumerate(nodes):
        pc = literal(node.pc)
        seq = blocks[node.pc]
        edges = {nodes[z].pc: z for z in node.successors}

        def jump(target):
            if target in edges:
                return f'goto L{edges[target]};'
            tail = f'[[clang::musttail]] return b{target}(m);' if target in blocks else 'return;'
            return f'save({literal(target)}); {tail}'

        yield f'L{k}: {{'
        yield f'  if (left < {len(seq)}) {{ save({pc}); {ordinary(node.pc)} }}'
        yield f'  if (std::atomic_ref(m.cancel).load(std::memory_order_relaxed)) return save({pc});'
        yield f'  m.record_entry({pc}); ++count;'
        if stack:
            guards, operands = graph_grants.bind_node(k, seq, slots, bind, fuse)
        else:
            guards, operands = bind(seq, 'false')
        for j, (i, body, out, cc) in enumerate(seq):
            fault = f'return save({literal(i.address)}, true);'
            if j in guards:
                key, expr = guards[j]
                yield f'  auto* const {key} = {expr}; if (!{key}) {fault}'
            if j in operands:
                body, _, _ = lower(i, operands[j])
            yield '  {'
            for line in body:
                # Both predicted and unexpected returns read the real
                # guest word. Only proven local destinations skip text().
                if i.mnemonic == 'ret' and edges:
                    other = ' && '.join(f'target != {literal(t)}' for t in edges)
                    line = line.replace('!m.memory.text(target)', f'({other} && !m.memory.text(target))')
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
                        yield f'    if (target == {literal(t)}) goto L{z};'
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
