"""Specialize bounded direct-call traces using one proof per input pointer.

Only inventory-approved instructions are eligible. A grant and the values
forwarded from it live inside one single-owner dispatch, with no calls into
guest services. All writes remain visible, including spills, PUSH and CALL.
"""
from fex_regions_aot import (REG, RETURNS, Unsupported, require, literal, X86_OP_MEM,
                             X86_OP_REG, X86_OP_IMM)
from native_region import call_event, tail


class Frame:
    def __init__(self, data_offsets=False):
        self.data_offsets = data_offsets
        # A known address is (entry GPR, signed displacement). Any other
        # register may still carry data, but cannot authorize an access.
        self.origin = {j: (j, 0) for j in range(16)}
        self.grants = {}
        self.saved = {}
        self.forwarded = 0
        self.lines = []
        self.targets = ()
        # Each scalar lane points at an immutable local spill snapshot,
        # independent of subsequent writes to its original stack slot.
        self.lanes = {}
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

    def payload(self, base, width):
        # Register-forwarded loads do not touch the borrowed backing.
        if self.data_offsets:
            self.emit(f'm.frame_payload<{int(base == 4)}>({width});')

    def store(self, address, width, value, origin=None):
        ptr = self.access(address, width)
        self.payload(address[0], width)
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
        return name

    def load(self, address, width, result):
        ptr = self.access(address, width)
        base, d = address
        require(base == 4)
        if (d, width) in self.saved:
            name, origin = self.saved[d, width]
            self.emit(f'std::memcpy({result}, &{name}, {width});')
            self.forwarded += 1
            return origin
        # A narrow read wholly inside an intact wider slot needs only
        # its bytes. It cannot inherit the wider pointer's provenance.
        for (x, w), (name, _) in self.saved.items():
            if x <= d and d+width <= x+w:
                self.emit(f'std::memcpy({result}, reinterpret_cast<const uint8_t*>(&{name}) + {d-x}, {width});')
                self.forwarded += 1
                return None
        self.payload(base, width)
        self.emit(f'std::memcpy({result}, {ptr}, {width});')
        return None

    def step(self, i, slot_name=None):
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

        if op == 'lea':
            dst, src = args
            require(dst.size == 8 and src.type == X86_OP_MEM)
            j = gpr(dst)
            base, d = address(src)
            require(base == 4)
            self.origin[j] = base, d
            self.emit(f'regs[{j}] = entrySP + {literal(d)};')
            return
        if op in ('mov', 'vmovss', 'vmovsd', 'vmovlpd', 'vmovlps'):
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
                key = j, width
                if write:
                    saved = self.lanes.get(key)
                    name = self.store(addr, width, '&'+saved if saved else ptr)
                    if name:
                        self.lanes[key] = name
                else:
                    saved = self.saved.get((addr[1], width)) if addr[0] == 4 else None
                    if saved and saved[0] == self.lanes.get(key):
                        self.forwarded += 1
                    else:
                        self.load(addr, width, ptr)
                    for k in (4, 8):
                        self.lanes.pop((j, k), None)
                    if saved:
                        self.lanes[key] = saved[0]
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
                require(slot_name and args[0].type == X86_OP_IMM)
                self.emit(f'const uint64_t {slot_name} = {literal(i.address+i.size)};')
                self.store(slot, 8, '&'+slot_name)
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

    def prefix(self, seq):
        # An outer call may prepare its arguments with scalar arithmetic.
        # Keep each dynamic pointer read in place: it may alias the frame.
        # A dereference must consume the immediately preceding load and
        # overwrite its own base, so it cannot split an existing RAM group.
        pointer = None
        for j, (i, body, _, _) in enumerate(seq[:-1]):
            op, args = i.mnemonic, i.operands
            next_pointer = None
            if op == 'mov' and args[0].type == X86_OP_REG and args[1].type == X86_OP_MEM and (
                    i.reg_name(args[1].mem.base) == 'rip' or args[1].mem.base == pointer):
                mem = args[1].mem
                require(not mem.index and not mem.segment and args[0].size == 8)
                require(i.reg_name(mem.base) == 'rip' or mem.base == args[0].reg)
                next_pointer = args[0].reg
                self.origin[REG[i.reg_name(next_pointer)]] = None
            elif op in ('vaddss', 'vsubss', 'vmulss', 'vdivss'):
                require(all(a.type == X86_OP_REG for a in args))
                self.lanes.clear()
            else:
                self.step(i)
                pointer = None
                continue
            pointer = next_pointer
            fail = f'{{ {self.flags}return m.refuse({literal(i.address)}, m.left - {j}); }}'
            self.emit('{')
            for line in body:
                self.emit('  '+line.replace('return;', fail))
            self.emit('}')

    def block(self, seq, index, shortcuts, outer, dispatch_stats):
        start, last = seq[0][0].address, seq[-1][0]
        size = last.address+last.size-start
        self.emit(f'if (!m.enter({literal(start)}, {size}, {len(seq)})) {{ {self.flags}return; }}')
        # -1 is the optional outer caller. 0, 1 and 2 are the wrapper,
        # leaf and wrapper continuation respectively.
        if index == (-1 if outer else 0):
            self.emit('if (m.links) ++m.links->frames;')
        if index == -1:
            self.prefix(seq)
        else:
            for i, *_ in seq[:-1]:
                self.step(i)
        if index <= 0:
            self.step(last, 'outer' if index == -1 else 'resume')
            self.emit(f'm.commit({literal(seq[-1][2][0])}, m.left - {len(seq)});')
            return
        # A later external store can overwrite either return slot.
        sp = self.origin[4]
        require(sp is not None and sp[0] == 4)
        ptr = self.access(sp, 8)
        self.payload(4, 8)
        self.origin[4] = 4, sp[1]+8
        self.emit('{')
        self.emit(f'  uint64_t target; std::memcpy(&target, {ptr}, 8);')
        self.emit('  if (!target || target >= (1ULL << 47) || !m.memory.text(target)) {')
        self.emit(f'    {self.flags}return m.refuse({literal(last.address)}, m.left - {len(seq)-1});')
        self.emit('  }')
        self.emit('  regs[4] += 8;')
        self.emit(f'  m.commit(target, m.left - {len(seq)});')
        if index == 1:
            self.emit(f'  if (target != resume) {{ {self.flags}{tail(None, dispatch_stats)} }}')
        else:
            if self.flags:
                self.emit('  '+self.flags.rstrip())
            options = (outer,) if outer else shortcuts.get(last.address, ())
            if len(options) <= 4:
                self.targets = sorted(options)
                for pc in self.targets:
                    self.emit(f'  if (target == {literal(pc)}) {{ {tail(f"b{pc}", dispatch_stats)} }}')
            self.emit('  ' + tail(None, dispatch_stats))
        self.emit('}')

    def render(self, count):
        require(self.forwarded >= 2 and len(self.grants) <= 2)
        out = [f'  if (budget >= {count}) {{',
               '    [[maybe_unused]] const uint64_t entrySP = regs[4];']
        for j, (lo, hi) in self.grants.items():
            out.append(f'    constexpr int64_t low{j} = {lo}LL;')
            if self.data_offsets:
                probe = f'm.affine_ram<true, {int(j == 4)}>(regs[{j}], low{j}, {hi-lo})'
            else:
                probe = f'm.ram<true>(regs[{j}] + {literal(lo)}, {hi-lo})'
            out.append(f'    auto* frame{j} = {probe};')
        out.append('    if ('+' && '.join(f'frame{j}' for j in self.grants)+') {')
        out.extend('      '+line for line in self.lines)
        return out+['    }', '  }']


def trace(seq, blocks, shortcuts, *, dispatch_stats=False, data_offsets=False, call_events=False, references=None):
    """Probe the entire fast path before touching architectural state.
    A miss runs the original guarded code, including its precise resumes.
    """
    last, _, edges, _ = seq[-1]
    if last.mnemonic != 'call' or len(edges) != 2:
        return []
    # Fuse at most one outer caller. Its continuation may branch or
    # call again: re-enter the ordinary block only on the exact RET.
    outer = None
    inner = blocks.get(edges[0])
    parts = [seq]
    if inner and inner[-1][0].mnemonic == 'call':
        if edges[1] not in blocks or len(seq) > 20:
            return []
        outer = edges[1]
        edges = inner[-1][2]
        if len(edges) != 2:
            return []
        parts.append(inner)
    parts.extend(blocks.get(e) for e in edges)
    if any(not s or len(s) > 16 or s[-1][0].mnemonic not in RETURNS for s in parts[-2:]):
        return []
    count = sum(map(len, parts))
    if count > (48 if outer else 32):
        return []
    frame = Frame(data_offsets)
    try:
        for index, part in enumerate(parts, -1 if outer else 0):
            if dispatch_stats and part is not seq:
                frame.emit('if (m.links) { ++m.links->local; ++m.links->transfers.fused_local; }')
            frame.block(part, index, shortcuts, outer, dispatch_stats)
            if call_events and index <= 0:
                frame.emit(call_event(part[-1][2]))
        if outer:
            # Require a single, statically-derived stack grant for the
            # larger specialization to repay the additional code size.
            require(len(frame.grants) == 1 and frame.forwarded >= 4)
        lines = frame.render(count)
        # A rejected specialization contributes no direct return edges.
        if references is not None:
            references.update(frame.targets)
        return lines
    except Unsupported:
        return []
