"""Specialize bounded direct-call traces using one proof per input pointer.

Only inventory-approved instructions are eligible. A grant and the values
forwarded from it live inside one single-owner dispatch, with no calls into
guest services. All writes remain visible, including spills, PUSH and CALL.
"""
from fex_regions_aot import (REG, Unsupported, require, literal, X86_OP_MEM,
                             X86_OP_REG, X86_OP_IMM)


class Frame:
    def __init__(self):
        # A known address is (entry GPR, signed displacement). Any other
        # register may still carry data, but cannot authorize an access.
        self.origin = {j: (j, 0) for j in range(16)}
        self.grants = {}
        self.saved = {}
        self.forwarded = 0
        self.lines = []
        self.flags = ''

    def emit(self, line):
        self.lines.append(line)

    def access(self, address, width):
        require(address is not None)
        base, d = address
        lo, hi = self.grants.get(base, (d, d+width))
        lo, hi = min(lo, d), max(hi, d+width)
        require(hi-lo <= 256)
        self.grants[base] = lo, hi
        return f'frame{base} + ({d}LL - low{base})'

    def store(self, address, width, value, origin=None):
        ptr = self.access(address, width)
        name = f'spill{len(self.lines)}'
        self.emit(f'uint{8*width}_t {name};')
        self.emit(f'std::memcpy(&{name}, {value}, {width});')
        self.emit(f'std::memcpy({ptr}, &{name}, {width});')
        base, d = address
        # A store through a different input may alias ANY stack byte.
        # Partial overlap invalidates the older slot in its entirety.
        if base != 4:
            self.saved.clear()
            return
        for x, w in list(self.saved):
            if x < d+width and d < x+w:
                del self.saved[x, w]
        self.saved[d, width] = name, origin

    def load(self, address, width, result):
        ptr = self.access(address, width)
        base, d = address
        require(base == 4)
        if (d, width) in self.saved:
            name, origin = self.saved[d, width]
            self.emit(f'std::memcpy({result}, &{name}, {width});')
            self.forwarded += 1
            return origin
        self.emit(f'std::memcpy({result}, {ptr}, {width});')
        return None

    def step(self, i):
        op, args = i.mnemonic, i.operands
        require(i.addr_size == 8 and not any(i.prefix))

        def gpr(a):
            require(a.type == X86_OP_REG and a.size in (4, 8))
            name = i.reg_name(a.reg)
            require(name in REG)
            return REG[name]

        def address(a):
            x = a.mem
            require(not x.index and not x.segment and x.base)
            src = self.origin.get(REG.get(i.reg_name(x.base)))
            require(src is not None)
            return src[0], src[1]+x.disp

        if op in ('mov', 'vmovss', 'vmovsd'):
            require(len(args) == 2)
            dst, src = args
            if dst.type == src.type == X86_OP_REG:
                require(op == 'mov' and dst.size == src.size == 8)
                x, y = gpr(dst), gpr(src)
                self.origin[x] = self.origin[y]
                self.emit(f'regs[{x}] = regs[{y}];')
                return
            write = dst.type == X86_OP_MEM
            mem, reg = (dst, src) if write else (src, dst)
            require(mem.type == X86_OP_MEM and reg.type == X86_OP_REG)
            addr, width = address(mem), mem.size
            require(width in (4, 8))
            if op == 'mov':
                require(width == reg.size)
                j = gpr(reg)
                if write:
                    self.store(addr, width, f'&regs[{j}]', self.origin[j] if width == 8 else None)
                else:
                    if width == 4:
                        self.emit(f'regs[{j}] = 0;')
                    self.origin[j] = self.load(addr, width, f'&regs[{j}]')
            else:
                name = i.reg_name(reg.reg)
                require(name.startswith('xmm') and 0 <= int(name[3:]) < 16)
                j = int(name[3:])
                ptr = f'm.xmm + {16*j}'
                if write:
                    self.store(addr, width, ptr)
                else:
                    self.load(addr, width, ptr)
                    self.emit(f'std::memset({ptr} + {width}, 0, {16-width});')
                    self.emit(f'm.modified |= {1 << j};')
            return

        sp = self.origin[4]
        require(sp is not None and sp[0] == 4)
        if op in ('push', 'call'):
            slot = 4, sp[1]-8
            if op == 'push':
                require(args[0].size == 8)
                j = gpr(args[0])
                self.store(slot, 8, f'&regs[{j}]', self.origin[j])
            else:
                require(args[0].type == X86_OP_IMM)
                self.emit(f'const uint64_t resume = {literal(i.address+i.size)};')
                self.store(slot, 8, '&resume')
            self.origin[4] = slot  # PUSH RSP saves the pre-decrement value.
            self.emit('regs[4] -= 8;')
        elif op == 'pop':
            j = gpr(args[0])
            require(j != 4 and args[0].size == 8)
            self.origin[j] = self.load(sp, 8, f'&regs[{j}]')
            self.origin[4] = 4, sp[1]+8
            self.emit('regs[4] += 8;')
        elif op in ('add', 'sub'):
            require(gpr(args[0]) == 4 and args[0].size == 8 and args[1].type == X86_OP_IMM)
            imm = args[1].imm
            # No other admitted op reads flags. Materialize the latest
            # definition only at an exit, even on a declined RET.
            self.flags = f'm.add(entrySP + {literal(sp[1])}, {literal(imm)}, 64, {int(op=="sub")}); '
            delta = imm if op == 'add' else -imm
            self.origin[4] = 4, sp[1]+delta
            self.emit(f'regs[4] += {literal(delta)};')
        else:
            raise Unsupported()

    def block(self, seq, index, shortcuts):
        start, last = seq[0][0].address, seq[-1][0]
        size = last.address+last.size-start
        self.emit(f'if (!m.enter({literal(start)}, {size}, {len(seq)})) {{ {self.flags}return; }}')
        if not index:
            self.emit('if (m.links) ++m.links->frames;')
        for i, *_ in seq[:-1]:
            self.step(i)
        if not index:
            self.step(last)
            self.emit(f'm.commit({literal(seq[-1][2][0])}, m.left - {len(seq)});')
            return
        # A later external store can overwrite either return slot.
        sp = self.origin[4]
        require(sp is not None and sp[0] == 4)
        ptr = self.access(sp, 8)
        self.origin[4] = 4, sp[1]+8
        self.emit('{')
        self.emit(f'  uint64_t target; std::memcpy(&target, {ptr}, 8);')
        self.emit('  if (!target || target >= (1ULL << 47) || !m.memory.text(target)) {')
        self.emit(f'    {self.flags}return m.refuse({literal(last.address)}, m.left - {len(seq)-1});')
        self.emit('  }')
        self.emit('  regs[4] += 8;')
        self.emit(f'  m.commit(target, m.left - {len(seq)});')
        if index == 1:
            self.emit(f'  if (target != resume) {{ {self.flags}return; }}')
        else:
            if self.flags:
                self.emit('  '+self.flags.rstrip())
            options = shortcuts.get(last.address, ())
            if len(options) <= 4:
                for pc in sorted(options):
                    self.emit(f'  if (target == {literal(pc)}) {{ [[clang::musttail]] return b{pc}(m); }}')
            self.emit('  return;')
        self.emit('}')

    def render(self, count):
        require(self.forwarded >= 2 and len(self.grants) <= 2)
        out = [f'  if (budget >= {count}) {{',
               '    [[maybe_unused]] const uint64_t entrySP = regs[4];']
        for j, (lo, hi) in self.grants.items():
            out.append(f'    constexpr int64_t low{j} = {lo}LL;')
            out.append(f'    auto* frame{j} = m.ram<true>(regs[{j}] + {literal(lo)}, {hi-lo});')
        out.append('    if ('+' && '.join(f'frame{j}' for j in self.grants)+') {')
        out.extend('      '+line for line in self.lines)
        return out+['    }', '  }']


def trace(seq, blocks, shortcuts):
    """Probe the entire fast path before touching architectural state.
    A miss runs the original guarded code, including its precise resumes.
    """
    last, _, edges, _ = seq[-1]
    if last.mnemonic != 'call' or len(edges) != 2:
        return []
    parts = [seq, *(blocks.get(e) for e in edges)]
    if any(not s or len(s) > 16 or s[-1][0].mnemonic != 'ret' for s in parts[1:]):
        return []
    count = sum(map(len, parts))
    if count > 32:
        return []
    frame = Frame()
    try:
        for index, part in enumerate(parts):
            frame.block(part, index, shortcuts)
        return frame.render(count)
    except Unsupported:
        return []
