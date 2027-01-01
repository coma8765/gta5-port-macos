"""Scalar x86-64 extensions for the experimental native dispatcher."""
import native_atomic
import native_cache
import native_strings
from capstone.x86_const import X86_OP_REG, X86_OP_MEM, X86_OP_IMM
from fex_regions_aot import COND, REG, Unsupported, literal, lower as base_lower, require


HIGH_BYTES = ('ah', 'ch', 'dh', 'bh')


def byte_lane(i, operand):
    """Return (parent GPR index, bit offset) for a decoded byte register."""
    require(operand.type == X86_OP_REG and operand.size == 1)
    name = i.reg_name(operand.reg)
    if name in HIGH_BYTES:
        require(not i.rex)
        return HIGH_BYTES.index(name), 8
    require(name in REG and (i.rex or REG[name] < 4))
    return REG[name], 0


def byte_read(lane):
    reg, shift = lane
    return f'uint8_t(m.r[{reg}] >> {shift})'


def byte_write(lane, value):
    # Keep direct parent reads and writes visible to graph state transfer.
    reg, shift = lane
    dst = f'm.r[{reg}]'
    return f'{dst} = ({dst} & ~{literal(0xff << shift)}) | (uint64_t(uint8_t({value})) << {shift});'


def lower(i, operand=None):
    """Emit one instruction. Every dynamic refusal precedes any guest update."""
    try:
        return base_lower(i, operand)
    except Unsupported:
        pass

    out = []
    emit = out.append
    end = i.address + i.size
    op = i.mnemonic
    args = i.operands
    if op == 'nop':
        # Only padding prefixes and 90 or 0F 1F /0. An encoded address
        # (including a CS override) never requires a memory grant.
        raw = bytes(i.bytes).lstrip(b'\x66\x2e')
        if raw != b'\x90':
            # Only one REX, immediately before the multi-byte opcode.
            if raw and 0x40 <= raw[0] <= 0x4f:
                raw = raw[1:]
            require(raw.startswith(b'\x0f\x1f') and not (i.modrm & 0x38))
        return [], [end], None

    def reg(r):
        name = i.reg_name(r)
        require(name in REG)
        return f'm.r[{REG[name]}]'

    def address(a):
        x = a.mem
        require(not x.segment)
        terms = [literal(x.disp)]
        if x.base:
            terms.append(literal(end) if i.reg_name(x.base) == 'rip' else reg(x.base))
        if x.index:
            terms.append(f'{reg(x.index)} * {x.scale}')
        return operand or ' + '.join(terms)

    if op == 'lea':
        # REX.W can override 66. With 67 the address wraps at 32 bits.
        require(len(args) == 2 and not i.prefix[0] and not i.prefix[1])
        dst, src = args
        require(dst.type == X86_OP_REG and src.type == X86_OP_MEM and operand is None)
        require((i.addr_size == 8 and dst.size == 8 and i.rex & 8) or
                (i.addr_size == 4 and dst.size == 4))
        emit(f'{reg(dst.reg)} = uint{8*dst.size}_t({address(src)});')
        return out, [end], None
    if op == 'mov' and i.prefix[1] == 0x64:
        # An ordinary fixed-address grant cannot substitute for a
        # thread-relative address. Restrict this to displacement-only FS.
        require(len(args) == 2 and i.addr_size == 8 and not i.prefix[0] and operand is None)
        dst, src = args
        load = dst.type == X86_OP_REG
        mem = src if load else dst
        require(mem.type == X86_OP_MEM and i.reg_name(mem.mem.segment) == 'fs'
                and not mem.mem.base and not mem.mem.index and (i.modrm & 0xc7) == 4)
        slot = f'm.fs + {literal(mem.mem.disp)}'
        if load:
            require(dst.size == src.size == 8 and i.rex & 8)
            emit(f'uint64_t value; if (!m.read<8>({slot}, value)) return;')
            emit(f'{reg(dst.reg)} = value;')
        else:
            require(dst.size == 4 and src.type == X86_OP_IMM and i.imm_size == 4)
            emit(f'if (!m.write<4>({slot}, {literal(src.imm)})) return;')
        return out, [end], None
    if op in native_cache.OPS:
        require(operand is None)
        return native_cache.lower(i, address)
    require(i.addr_size == 8 and not i.prefix[1] and not i.prefix[3])
    require(i.prefix[2] in (0, 0x66))
    if op in native_strings.OPS:
        return native_strings.lower(i, operand)
    if op in native_atomic.OPS:
        require(operand is None or op not in native_atomic.BIT_STRINGS)
        return native_atomic.lower(i, address, reg)
    require(all(a.size in (1, 2, 4, 8) for a in args))
    require(not i.prefix[0])

    def read(a):
        if a.type == X86_OP_IMM:
            return literal(a.imm)
        if a.type == X86_OP_REG:
            if i.reg_name(a.reg) in HIGH_BYTES:
                require(op in ('mov', 'movzx', 'cmp', 'adc', 'sbb', 'mul', 'idiv'))
                return byte_read(byte_lane(i, a))
            return f'({reg(a.reg)} & mask({8*a.size}))'
        require(a.type == X86_OP_MEM)
        emit(f'uint64_t value; if (!m.read<{a.size}>({address(a)}, value)) return;')
        return 'value'

    def write(a, expr):
        if a.type == X86_OP_MEM:
            emit(f'if (!m.write<{a.size}>({address(a)}, {expr})) return;')
            return
        require(a.type == X86_OP_REG)
        if i.reg_name(a.reg) in HIGH_BYTES:
            require(op in ('mov', 'adc', 'sbb'))
            emit(byte_write(byte_lane(i, a), expr))
            return
        dst, bits = reg(a.reg), 8*a.size
        high = f'({dst} & ~mask({bits})) | ' if bits < 32 else ''
        emit(f'{dst} = {high}(({expr}) & mask({bits}));')

    def rmw(a):
        # Validate the entire writable span before changing even a flag.
        emit(f'auto* p = m.ram<true>({address(a)}, {a.size}); if (!p) return;')
        emit(f'uint64_t value = 0; std::memcpy(&value, p, {a.size});')
        return 'value'

    def store_rmw(a, expr):
        emit(f'value = {expr};')
        emit(f'std::memcpy(p, &value, {a.size});')

    if op == 'cmc':
        require(i.bytes == b'\xf5')
        return ['m.flags = m.flags ^ 1u;'], [end], None
    if op in ('mfence', 'lfence', 'sfence'):
        require(not args and i.size == 3)
        order = {'mfence': 'SEQ_CST', 'lfence': 'ACQUIRE', 'sfence': 'RELEASE'}[op]
        return [f'__atomic_thread_fence(__ATOMIC_{order});'], [end], None
    if op == 'pause':
        require(i.bytes == b'\xf3\x90')
        return ['__builtin_arm_yield();'], [end], None
    if op == 'cwde':
        require(not args and not i.prefix[2])
        return ['m.r[0] = uint32_t(sext(m.r[0], 16));'], [end], None
    if op == 'cwd':
        require(i.bytes == b'\x66\x99')
        return ['m.r[2] = (m.r[2] & ~mask(16)) | (m.r[0] & 0x8000 ? mask(16) : 0);'], [end], None
    if op in ('cdq', 'cqo', 'cdqe'):
        require(not args and not i.prefix[2])
        if op == 'cdqe':
            emit('m.r[0] = sext(m.r[0], 32);')
        else:
            bits = 32 if op == 'cdq' else 64
            emit(f'm.r[2] = (m.r[0] >> {bits-1}) & 1 ? mask({bits}) : 0;')
        return out, [end], None

    require(args)
    a = args[0]
    bits = 8*a.size
    if op in ('bsf', 'bsr', 'lzcnt', 'tzcnt', 'popcnt'):
        require(len(args) == 2 and bits in (16, 32, 64) and a.type == X86_OP_REG)
        src = args[1]
        require(src.size == a.size and src.type in (X86_OP_REG, X86_OP_MEM))
        # Capstone folds mandatory F3 into the opcode. Keep plain BSF/BSR
        # separate from the count instructions even with a REX prefix.
        prefix = bytes(i.bytes[:i.modrm_offset-2-int(bool(i.rex))])
        if op in ('bsf', 'bsr'):
            require(not prefix and src.type == X86_OP_REG and
                    (bits == 32 or (bits == 64 and op == 'bsr')))
            emit(f'const auto src = uint{bits}_t({read(src)});')
            # On zero the checked CPU writes back the old destination.
            index = 'std::countr_zero(src)' if op == 'bsf' else f'{bits-1} - std::countl_zero(src)'
            write(a, f'src ? {index} : {read(a)}')
            emit(f'(void)m.logic(src, {bits});')
            return out, [end], None
        if op == 'popcnt':
            require(prefix == b'\xf3' and bits in (32, 64))
            emit(f'const auto count = std::popcount(uint{bits}_t({read(src)}));')
            write(a, 'count')
            emit('m.flags = (m.flags & ~0x8d5u) | (count ? 0u : 64u);')
            return out, [end], None
        require(prefix in (b'\xf3', b'\x66\xf3', b'\xf3\x66'))
        if op == 'tzcnt':
            require(prefix == b'\xf3' and bits in (32, 64))
        count = 'countr_zero' if op == 'tzcnt' else 'countl_zero'
        emit(f'const auto zeros = std::{count}(uint{bits}_t({read(src)}));')
        write(a, 'zeros')
        # The checked backend clears the undefined arithmetic flags.
        emit(f'm.flags = (m.flags & ~0x8d5u) | (zeros == {bits}) | (zeros ? 0u : 64u);')
        return out, [end], None
    # Keep ordinary low bytes on the existing lowering paths.
    # Accept only the two-byte register encodings with a legacy high lane.
    if (op in ('test', 'or', 'xor', 'not') and bits == 8 and not i.rex and i.size == 2
            and i.modrm >= 0xc0 and i.bytes[0] in (0x84, 0x08, 0x0a, 0x30, 0xf6)
            and any(i.reg_name(x.reg) in HIGH_BYTES for x in args if x.type == X86_OP_REG)):
        dst = byte_lane(i, a)
        lhs = byte_read(dst)
        if op == 'not':
            require(len(args) == 1 and (i.modrm & 0x38) == 0x10)
            emit(byte_write(dst, f'~{lhs}'))
        else:
            require(len(args) == 2)
            rhs = byte_read(byte_lane(i, args[1]))
            if op == 'test':
                emit(f'(void)m.logic({lhs} & {rhs}, 8);')
            elif op == 'xor':
                # The high lane must be the source, never the destination.
                require(dst[1] == 0)
                emit(byte_write(dst, f'm.logic({lhs} ^ {rhs}, 8)'))
            else:
                emit(byte_write(dst, f'm.logic({lhs} | {rhs}, 8)'))
        return out, [end], None
    if (op in ('mov', 'movzx', 'cmp') and len(args) == 2 and args[1].type == X86_OP_REG
            and i.reg_name(args[1].reg) in HIGH_BYTES):
        require(bits in (16, 32) if op == 'movzx' else bits == 8 and not i.prefix[2])
        if op == 'cmp':
            emit(f'(void)m.add({read(a)}, {read(args[1])}, 8, true);')
        else:
            write(a, read(args[1]))
        return out, [end], None
    if op in ('bswap', 'movbe'):
        if op == 'bswap':
            require(len(args) == 1 and bits in (32, 64) and a.type == X86_OP_REG and not i.prefix[2])
        else:
            require(len(args) == 2 and bits in (16, 32, 64) and args[1].size == a.size)
            require({a.type, args[1].type} == {X86_OP_REG, X86_OP_MEM})
            require(i.modrm_offset == 3 + bool(i.rex) + (bits == 16))
        write(a, f'__builtin_bswap{bits}({read(args[-1])})')
        return out, [end], None
    if op == 'div':
        require(len(args) == 1 and a.type in (X86_OP_REG, X86_OP_MEM))
        emit(f'const uint64_t divisor = {read(a)};')
        if bits == 8:
            emit('const auto dividend = uint16_t(m.r[0]);')
            emit('if (divisor <= (dividend >> 8)) return;')
            emit('m.r[0] = (m.r[0] & ~mask(16)) | (dividend / divisor) | ((dividend % divisor) << 8);')
        else:
            # The quotient fits iff the high half is below the divisor.
            emit(f'if (divisor <= uint{bits}_t(m.r[2])) return;')
            wide = '__uint128_t' if bits == 64 else f'uint{bits*2}_t'
            emit(f'const auto dividend = ({wide}(m.r[2]) << {bits}) | uint{bits}_t(m.r[0]);')
            for regno, symbol in ((0, '/'), (2, '%')):
                high = f'(m.r[{regno}] & ~mask(16)) | ' if bits == 16 else ''
                emit(f'm.r[{regno}] = {high}(dividend {symbol} divisor);')
        return out, [end], None
    if op in ('adcx', 'adox'):
        require(len(args) == 2 and a.type == args[1].type == X86_OP_REG and bits in (32, 64))
        require(i.modrm_offset == 4 + bool(i.rex) and i.bytes[0] == (0x66 if op == 'adcx' else 0xf3))
        # Both chains use unsigned carry. Only the selected flag changes.
        shift = 0 if op == 'adcx' else 11
        wide = '__uint128_t' if bits == 64 else 'uint64_t'
        emit(f'const auto sum = {wide}({read(a)}) + {read(args[1])} + ((m.flags >> {shift}) & 1);')
        emit(f'm.flags = (m.flags & ~{1 << shift}u) | (uint32_t(sum >> {bits}) << {shift});')
        write(a, 'uint64_t(sum)')
        return out, [end], None
    if op in ('adc', 'sbb'):
        require(len(args) == 2 and a.type in (X86_OP_REG, X86_OP_MEM))
        b = args[1]
        if b.type == X86_OP_IMM:
            require(i.imm_size in (1, min(4, a.size)))
            rhs = f'sext({read(b)}, {8*i.imm_size})'
        else:
            require(b.size == a.size and (b.type == X86_OP_REG or
                    (a.type == X86_OP_REG and b.type == X86_OP_MEM)))
            rhs = read(b)
        lhs = rmw(a) if a.type == X86_OP_MEM else read(a)
        emit(f'const uint64_t x = {lhs}, y = uint{bits}_t({rhs});')
        emit('const unsigned carry = m.flags & 1;')
        # Use the masked sum for carry and the original operands for borrow.
        # Equality handles y + CF wrapping for ADC and x == y for SBB.
        if op == 'adc':
            sym, cf, sign = '+', 'v < x || (v == x && carry)', '~(x ^ y)'
        else:
            sym, cf, sign = '-', 'x < y || (x == y && carry)', '(x ^ y)'
        emit(f'uint64_t v = x {sym} y {sym} carry;')
        emit(f'v = m.logic(v, {bits});')
        emit(f'm.flags |= ({cf}) | ((x ^ y ^ v) & 16) | '
             f'((({sign} & (x ^ v)) >> {bits-1} & 1) << 11);')
        if a.type == X86_OP_MEM:
            store_rmw(a, 'v')
        else:
            write(a, 'v')
        return out, [end], None
    if op in ('jmp', 'call', 'push'):
        # Direct edges and PUSH r64 were handled by base_lower. Capture the
        # input before accessing the stack, even for CALL [rsp-8].
        require(len(args) == 1 and not any(i.prefix))
        if op == 'push' and a.type == X86_OP_IMM:
            require(i.imm_size in (1, 4))
            value = f'sext({literal(a.imm)}, {8*i.imm_size})'
        else:
            require(bits == 64 and a.type in (X86_OP_REG, X86_OP_MEM))
            value = read(a)
        if op != 'push':
            # As for RET, validate the guest target before committing any
            # state. Only Dispatcher::lookup can select a host function.
            emit(f'const uint64_t target = {value};')
            emit('if (!target || target >= (1ULL << 47) || !m.memory.text(target)) return;')
            value = literal(end)
        if op != 'jmp':
            slot = operand or 'm.r[4] - 8'
            emit(f'if (!m.write<8>({slot}, {value})) return;')
            emit('m.r[4] -= 8;')
        return out, [end] if op == 'push' else [], None
    if a.type == X86_OP_MEM and op in ('add', 'sub', 'and', 'or', 'xor', 'inc', 'dec'):
        # Only unprefixed or operand-size-prefixed forms. LOCK, segments,
        # and address-size overrides were declined before reaching here.
        if op in ('inc', 'dec'):
            require(len(args) == 1)
            result = f'm.add(value, 1, {bits}, {int(op == "dec")}, true)'
        else:
            require(len(args) == 2 and args[1].type in (X86_OP_REG, X86_OP_IMM))
            rhs = read(args[1])
            if op in ('add', 'sub'):
                result = f'm.add(value, {rhs}, {bits}, {int(op == "sub")})'
            else:
                sym = {'and': '&', 'or': '|', 'xor': '^'}[op]
                result = f'm.logic(value {sym} {rhs}, {bits})'
        rmw(a)
        store_rmw(a, result)
        return out, [end], None
    if op in ('blsi', 'blsr', 'blsmsk'):
        # VEX.NDD.LZ.0F38. The destination is vvvv, not ModRM.reg.
        require(len(args) == 2 and bits in (32, 64) and a.type == X86_OP_REG)
        src = args[1]
        require(src.size == a.size and (src.type == X86_OP_REG or
                (src.type == X86_OP_MEM and (op == 'blsi' or (op == 'blsr' and bits == 32)))))
        require(i.bytes[0] == 0xc4 and (i.bytes[1] & 0x9f) == 0x82
                and (i.bytes[2] & 0x87) == (0x80 if bits == 64 else 0))
        emit(f'const auto src = uint{bits}_t({read(src)});')
        expr = {'blsi': 'src & -src', 'blsr': 'src & (src - 1)', 'blsmsk': 'src ^ (src - 1)'}[op]
        emit(f'const auto result = {expr};')
        write(a, 'result')
        carry = 'src != 0' if op == 'blsi' else 'src == 0'
        emit(f'm.flags = (m.flags & ~0x8d5u) | ({carry}) | (result ? 0u : 64u) | ((result >> {bits-1}) << 7);')
        return out, [end], None
    if op == 'mulx':
        require(i.bytes[0] == 0xc4 and (i.bytes[1] & 31) == 2 and (i.bytes[2] & 0x87) == 0x83)
        require(len(args) == 3 and all(x.size == 8 for x in args) and
                a.type == args[1].type == X86_OP_REG and args[2].type in (X86_OP_REG, X86_OP_MEM))
        require(i.bytes[1] & 0x40 or (args[2].type == X86_OP_MEM and args[2].mem.index))
        # Snapshot implicit RDX and the explicit multiplier first. If both
        # destinations coincide only the high half is architecturally visible.
        emit(f'const auto product = __uint128_t(m.r[2]) * {read(args[2])};')
        if args[1].reg != a.reg:
            write(args[1], 'uint64_t(product)')
        write(a, 'uint64_t(product >> 64)')
        return out, [end], None
    if op in ('shlx', 'shrx', 'sarx', 'andn', 'bextr', 'bzhi', 'rorx', 'pext'):
        # VEX.L=0. BMI data and shift counts are GPRs, not XMM registers.
        require(len(args) == 3 and a.type == X86_OP_REG and bits in (32, 64))
        require(i.bytes[0] == 0xc4 and not any(i.prefix))
        ctrl = i.bytes[2]
        require((i.bytes[1] & 31) == (3 if op == 'rorx' else 2))
        require((ctrl & 7) == {'shlx': 1, 'sarx': 2, 'shrx': 3, 'rorx': 3, 'pext': 2}.get(op, 0))
        require(bool(ctrl & 128) == (bits == 64))
        src, sel = args[1:]
        if op == 'pext':
            require(bits == 64 and src.type == sel.type == X86_OP_REG and i.bytes[1] & 0x40)
            write(a, f'integer::pext({read(src)}, {read(sel)})')
        elif op == 'andn':
            require(src.type == X86_OP_REG and sel.type in (X86_OP_REG, X86_OP_MEM))
            require(src.size == sel.size == a.size)
            x, y = read(src), read(sel)
            write(a, f'm.logic(~{x} & {y}, {bits})')
        elif op == 'rorx':
            require((ctrl & 0x78) == 0x78 and sel.type == X86_OP_IMM)
            require(src.type in (X86_OP_REG, X86_OP_MEM) and src.size == a.size)
            # The pinned RORX decoder uses a different RIP base when the
            # memory operand is followed by the trailing immediate.
            require(src.type != X86_OP_MEM or i.reg_name(src.mem.base) != 'rip')
            write(a, f'std::rotr(uint{bits}_t({read(src)}), {sel.imm & (bits-1)})')
        else:
            require(src.type in (X86_OP_REG, X86_OP_MEM) and sel.type == X86_OP_REG)
            require(src.size == sel.size == a.size)
            if op == 'bzhi':
                emit(f'const unsigned index = uint8_t({read(sel)});')
                emit(f'const uint64_t result = {read(src)} & (index >= {bits} ? UINT{bits}_MAX : (1ULL << index) - 1);')
                write(a, 'result')
                emit(f'm.flags = (m.flags & ~0x8d5u) | (index >= {bits}) | (result ? 0u : 64u) | ((result >> {bits-1}) << 7);')
            elif op == 'bextr':
                x = read(src)
                emit(f'const unsigned control = uint16_t({read(sel)});')
                emit('const unsigned start = control & 255;')
                emit('const unsigned length = control >> 8;')
                emit(f'const uint64_t extracted = start < {bits} ? (uint{bits}_t({x}) >> start) & '
                     f'(length >= {bits} ? UINT{bits}_MAX : (1ULL << length) - 1) : 0;')
                write(a, 'extracted')
                emit('m.flags = (m.flags & ~0x841u) | (extracted ? 0u : 64u);')
            else:
                x = read(src)
                emit(f'const unsigned count = {read(sel)} & {bits-1};')
                if op == 'sarx':
                    write(a, f'uint64_t(int{bits}_t({x}) >> count)')
                else:
                    shift = '<<' if op == 'shlx' else '>>'
                    write(a, f'{x} {shift} count')
        return out, [end], None
    if op in ('bt', 'btr', 'bts', 'btc'):
        # A register index applied to memory can reach another word. Keep
        # that addressing mode outside the ordinary one-word RAM proof.
        require(len(args) == 2 and bits in (16, 32, 64))
        require(args[1].type in (X86_OP_REG, X86_OP_IMM))
        require(a.type == X86_OP_REG or (op == 'bt' and a.type == X86_OP_MEM and
                args[1].type == X86_OP_IMM and bits in (32, 64)))
        if op != 'bt':
            require(bits in (32, 64) and not i.prefix[2])
            require(args[1].size == (1 if args[1].type == X86_OP_IMM else a.size))
        emit(f'const unsigned bit = {read(args[1])} & {bits-1};')
        emit(f'm.flags = (m.flags & ~1u) | (({read(a)} >> bit) & 1);')
        if op == 'btr':
            write(a, f'{read(a)} & ~(1ULL << bit)')
        elif op == 'bts':
            write(a, f'{read(a)} | (1ULL << bit)')
        elif op == 'btc':
            write(a, f'{read(a)} ^ (1ULL << bit)')
        return out, [end], None
    if op in ('not', 'neg'):
        require(len(args) == 1 and a.type in (X86_OP_REG, X86_OP_MEM))
        value = rmw(a) if a.type == X86_OP_MEM else read(a)
        result = f'~{value}' if op == 'not' else f'm.add(0, {value}, {bits}, true)'
        if a.type == X86_OP_MEM:
            store_rmw(a, result)
        else:
            write(a, result)
        return out, [end], None
    if op in ('mov', 'movzx', 'movsx', 'cmp', 'add', 'sub', 'test', 'and', 'or', 'xor'):
        require(len(args) == 2 and any(x.size == 2 for x in args))
        b = args[1]
        require(a.type != X86_OP_MEM or b.type != X86_OP_MEM)
        rhs = read(b)
        if op in ('mov', 'movzx', 'movsx'):
            require(op == 'mov' or a.type == X86_OP_REG)
            write(a, f'sext({rhs}, {8*b.size})' if op == 'movsx' else rhs)
        else:
            require(bits == 16 and (a.type == X86_OP_REG or op in ('cmp', 'test')))
            lhs = read(a)
            if op in ('cmp', 'add', 'sub'):
                expr = f'm.add({lhs}, {rhs}, 16, {int(op != "add")})'
            else:
                sym = {'test':'&', 'and':'&', 'or':'|', 'xor':'^'}[op]
                expr = f'm.logic({lhs} {sym} {rhs}, 16)'
            if op in ('cmp', 'test'):
                emit(f'(void){expr};')
            else:
                write(a, expr)
    elif op in ('inc', 'dec'):
        require(len(args) == 1 and a.type == X86_OP_REG)
        write(a, f'm.add({read(a)}, 1, {bits}, {int(op == "dec")}, true)')
    elif op.startswith('set') and 'j' + op[3:] in COND:
        require(len(args) == 1 and bits == 8)
        write(a, f'm.cond({COND.index("j" + op[3:])})')
    elif op.startswith('cmov') and 'j' + op[4:] in COND:
        require(len(args) == 2 and a.type == X86_OP_REG and a.size == args[1].size)
        # CMOV always reads memory. A false r32 move also clears the high half.
        rhs = read(args[1])
        write(a, f'm.cond({COND.index("j" + op[4:])}) ? {rhs} : {read(a)}')
    elif op in ('mul', 'imul') and len(args) == 1:
        require(a.type in (X86_OP_REG, X86_OP_MEM))
        # Snapshot the source before changing AX or either half of RDX:RAX.
        if op == 'imul':
            require(bits == 64)
            emit(f'const auto product = __int128_t(int64_t(m.r[0])) * int64_t({read(a)});')
            overflow = 'product != int64_t(product)'
        else:
            require(bits in (8, 32, 64))
            wide = '__uint128_t' if bits == 64 else 'uint64_t'
            emit(f'const auto product = {wide}(uint{bits}_t(m.r[0])) * {read(a)};')
            overflow = f'product >> {bits}'
        if bits == 8:
            emit('m.r[0] = (m.r[0] & ~mask(16)) | uint16_t(product);')
            emit('(void)m.logic(product, 8);')
        else:
            emit(f'm.r[0] = m.logic(uint64_t(product), {bits});')
            emit(f'm.r[2] = uint64_t(product >> {bits});')
        emit(f'm.flags |= {overflow} ? 0x801u : 0u;')
    elif op == 'imul':
        require(a.type == X86_OP_REG and bits in (16, 32, 64) and len(args) in (2, 3))
        require(len(args) == 2 or args[2].type == X86_OP_IMM)
        require(bits >= 32 or len(args) != 2 or args[1].type != X86_OP_MEM or i.reg_name(args[1].mem.base) != 'rip')
        x, y = map(read, args[-2:])
        emit(f'int{bits}_t product;')
        emit(f'const bool overflow = __builtin_mul_overflow(int{bits}_t({x}), int{bits}_t({y}), &product);')
        # The checked FEX backend and Unicorn derive SF/ZF/PF from the low
        # product and clear AF even though x86 leaves these flags undefined.
        write(a, f'm.logic(uint64_t(product), {bits})')
        emit('m.flags |= overflow ? 0x801u : 0u;')
    elif op == 'idiv':
        require(len(args) == 1 and (bits >= 32 or a.type == X86_OP_REG))
        emit(f'const int64_t divisor = int{bits}_t({read(a)});')
        if bits == 8:
            emit('const int64_t dividend = int16_t(m.r[0]);')
        elif bits < 64:
            emit(f'const int64_t dividend = int{2*bits}_t((m.r[2] << {bits}) | uint{bits}_t(m.r[0]));')
        else:
            # Keep fast signed 64-bit division. A true 128-bit dividend exits.
            emit('const int64_t dividend = int64_t(m.r[0]);')
            emit('if (m.r[2] != uint64_t(dividend >> 63)) return;')
        emit('if (!divisor || (dividend == INT64_MIN && divisor == -1)) return;')
        emit('const int64_t quotient = dividend / divisor;')
        if bits < 64:
            emit(f'if (quotient != int{bits}_t(quotient)) return;')
        if bits == 8:
            emit('m.r[0] = (m.r[0] & ~mask(16)) | uint8_t(quotient) | (uint8_t(dividend % divisor) << 8);')
        else:
            for regno, expr in ((0, 'quotient'), (2, 'dividend % divisor')):
                high = f'(m.r[{regno}] & ~mask(16)) | ' if bits == 16 else ''
                emit(f'm.r[{regno}] = {high}uint{bits}_t({expr});')
    elif op in ('rol', 'ror', 'shl', 'shr', 'sar', 'shld', 'shrd'):
        double = op in ('shld', 'shrd')
        require(len(args) == (3 if double else 2))
        b = args[-1]
        require(b.type == X86_OP_IMM or (b.type == X86_OP_REG and i.reg_name(b.reg) == 'cl'))
        count_mask = 63 if bits == 64 else 31
        lane = None
        if double:
            require(bits >= 16 and a.type == args[1].type == X86_OP_REG and b.type == X86_OP_IMM)
            src, incoming = read(a), read(args[1])
            count = b.imm & count_mask
            # For undefined 16-bit counts > 16 the checked CPU continues
            # rotating the pair. Swap the words after one full-width shift.
            if count > bits:
                src, incoming = incoming, src
                count -= bits
            emit(f'const unsigned count = {count};')
        elif a.type == X86_OP_MEM:
            require(bits >= 32 or (op == 'shl' and bits == 16) or
                    (op == 'shr' and bits == 8 and b.type == X86_OP_IMM and not i.prefix[2]))
            src = rmw(a)
        else:
            lane = byte_lane(i, a) if bits == 8 else None
            src = byte_read(lane) if lane else read(a)
        # Snapshot CL before writing an alias. Implicit one is an immediate
        # without an encoded byte. Only a masked count of zero preserves flags.
        if not double:
            emit(f'const unsigned count = {read(b)} & {count_mask};')
        if op in ('rol', 'ror'):
            rotate = 'rotl' if op == 'rol' else 'rotr'
            emit(f'const auto result = std::{rotate}(uint{bits}_t({src}), count);')
            carry = 'result & 1' if op == 'rol' else f'result >> {bits-1}'
            other = f'result >> {bits-1}' if op == 'rol' else f'(result >> {bits-2}) & 1'
            emit('if (count) {')
            emit(f'    const unsigned carry = {carry};')
            emit(f'    m.flags = (m.flags & ~0x801u) | carry | ((({other}) ^ carry) << 11);')
        else:
            emit(f'const uint64_t old = {src};')
            if op in ('shl', 'shld'):
                result, carry = 'old << count', f'(old >> (({bits} - count) & 63)) & 1'
                prior = 'carry'
            else:
                result = f'uint64_t(int{bits}_t(old) >> count)' if op == 'sar' else 'old >> count'
                source = f'uint64_t(int{bits}_t(old))' if op == 'sar' else 'old'
                carry = f'({source} >> ((count - 1) & 63)) & 1'
                # The last right shift moved the prior sign one bit lower.
                prior = f'((result >> {bits-2}) & 1)'
            if double and count:
                # Never shift by 64 when the masked immediate is zero.
                opposite = '>>' if op == 'shld' else '<<'
                result = f'({result}) | ({incoming} {opposite} {bits-count})'
            emit(f'const uint64_t result = {result};')
            emit('if (count) {')
            emit(f'    m.logic(result, {bits});')
            emit(f'    const unsigned carry = {carry};')
            overflow = '0' if op == 'sar' else f'({prior} ^ ((result >> {bits-1}) & 1))'
            emit(f'    m.flags |= carry | ({overflow} << 11);')
        emit('}')
        if a.type == X86_OP_MEM:
            store_rmw(a, 'result')
        elif lane:
            emit(byte_write(lane, 'result'))
        else:
            write(a, 'result')
    else:
        raise Unsupported()
    return out, [end], None
