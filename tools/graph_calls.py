"""Bounded direct-call specialization inside a validated offset graph."""
from fex_regions_aot import REG, Unsupported, X86_OP_MEM, literal, require
from graph_grants import _ENTRY, _apply, _effect
from native_frame import Frame
from native_region import local, modified


def output_offset(caller, reg):
    """Recover one LEA relative to the caller's pre-CALL stack pointer."""
    state = _ENTRY
    pointer = None
    for i, body, *_ in caller[:-1]:
        if modified(i, body) & (1 << reg) or any(
                REG.get(i.reg_name(r)) == reg for r in i.regs_access()[1]):
            pointer = None
        if i.mnemonic == 'lea' and REG.get(i.reg_name(i.operands[0].reg)) == reg:
            dst, src = i.operands
            require(i.addr_size == dst.size == 8 and src.type == X86_OP_MEM)
            m = src.mem
            base = REG.get(i.reg_name(m.base))
            require(not m.index and not m.segment and base in (4, 5))
            origin = state[base-4]
            require(origin is not None)
            pointer = origin[0], origin[1]+m.disp
        state = _apply(state, _effect(i, body))
    sp = state[0]
    require(pointer and sp and pointer[0] == sp[0] == 4)
    return pointer[1]-sp[1]


class Calls(Frame):
    def store(self, address, width, value, origin=None):
        if address[0] == 4:
            return super().store(address, width, value, origin)
        # Conditional on the complete disjointness proof in render_call.
        # No address based on this second input may be read by Frame.load.
        old = self.saved.copy()
        super().store(address, width, value, origin)
        self.saved = old

    def call(self, i, name):
        self.step(i, name)
        slot = self.origin[4][1]
        return slot, self.saved[slot, 8]

    def enter(self, seq):
        require(len(seq) <= 16)
        pc = literal(seq[0][0].address)
        self.emit('if (std::atomic_ref(m.cancel).load(std::memory_order_relaxed)) '
                  f'return save({pc});')
        self.emit(f'm.record_entry({pc}); ++count;')
        for i, body, *_ in seq[:-1]:
            if i.mnemonic not in ('push', 'pop', 'add', 'sub'):
                require(not (modified(i, body) & (1 << 4)))
            self.step(i)
        self.emit(local(self.flags))
        self.flags = ''
        self.emit(f'left -= {len(seq)-1};')

    def ret(self, seq, pushed, name):
        self.enter(seq)
        slot, value = pushed
        sp = self.origin[4]
        require(sp == (4, slot) and self.saved.get((slot, 8)) == value)
        ptr = self.access(sp, 8)
        pc = literal(seq[-1][0].address)
        self.emit('{')
        self.emit(f'  uint64_t target; std::memcpy(&target, {ptr}, 8);')
        self.emit(f'  if (target != {name}) {{')
        self.emit('    if (!target || target >= (1ULL << 47) || !m.memory.text(target))')
        self.emit(f'      return save({pc}, true);')
        self.emit('    regs[4] += 8; --left; return save(target);')
        self.emit('  }')
        self.emit('  regs[4] += 8; --left;')
        self.emit('}')
        self.origin[4] = 4, slot+8

    def render_call(self, caller, cost, dest):
        require(self.forwarded >= 2 and len(self.grants) == 2)
        base = next(b for b in self.grants if b != 4)
        delta = output_offset(caller, base)
        lo, hi = self.grants[4]
        a, b = self.grants[base]
        require(delta+a >= hi or delta+b <= lo)
        start, end = min(lo, delta+a), max(hi, delta+b)
        require(end-start <= 256)
        # The actual input must agree even if future lowering learns new
        # implicit clobbers. A single full-width RAM grant precludes wrap,
        # cross-allocation aliasing, executable writes and pending fences.
        return [
            f'if (left >= {cost} && regs[{base}] == regs[4] + {literal(delta)}) {{',
            '  const uint64_t entrySP = regs[4];',
            f'  if (auto* frame4 = m.stack_ram<true, false>(entrySP + {literal(start)}, {end-start})) {{',
            f'    constexpr int64_t low4 = {start}, low{base} = {a};',
            f'    auto* frame{base} = frame4 + {delta+a-start};',
            '    if (m.links) ++m.links->frames;',
            *('    '+line for line in self.lines if line),
            '    '+dest,
            '  }',
            '}',
        ]


def specialize(graph, blocks, k, carry, ingress):
    """Keep the ordinary graph on a miss, before committing the CALL."""
    nodes = graph.nodes

    def edge(u, pc):
        v = next((j for j in nodes[u].successors if nodes[j].pc == pc), None)
        require(v is not None)
        return v

    def block(u, kind):
        require(nodes[u].kind == kind)
        return blocks[nodes[u].pc]

    try:
        caller = block(k, 'call')
        target, resume = caller[-1][2]
        w = edge(k, target)
        wrapper = block(w, 'call')
        child, after = wrapper[-1][2]
        l = edge(w, child)
        leaf = block(l, 'ret')
        r = edge(l, after)
        tail = block(r, 'ret')
        dest = edge(r, resume)
        require(len({k, w, l, r, dest}) == 5)
        # The original caller proof stays live up to the final RET edge.
        # ingress handles any refresh needed at the continuation.
        require({(k, w), (w, l), (l, r)} <= carry)
        cost = 1 + len(wrapper) + len(leaf) + len(tail)
        require(cost <= 48)
        frame = Calls()
        outer = frame.call(caller[-1][0], 'outer')
        frame.emit('--left;')
        frame.enter(wrapper)
        inner = frame.call(wrapper[-1][0], 'inner')
        frame.emit('--left;')
        frame.ret(leaf, inner, 'inner')
        frame.ret(tail, outer, 'outer')
        return frame.render_call(caller, cost, ingress(r, dest))
    except Unsupported:
        return []
