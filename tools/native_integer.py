"""Scalar x86-64 extensions for the experimental native dispatcher."""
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
    require(i.addr_size == 8 and not i.prefix[1] and not i.prefix[3])
    require(i.prefix[2] in (0, 0x66) and all(a.size in (1, 2, 4, 8) for a in args))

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

    if op == 'rep movsq':
        require(i.bytes == b'\xf3\x48\xa5' and operand is None)
        # Mirror checked single stepping. Each successful transfer returns
        # to this PC, so a budget cut or fault resumes at the next element.
        # The zero-count step advances RIP without touching either address.
        emit(f'const uint64_t target = m.r[1] ? {literal(i.address)} : {literal(end)};')
        emit('if (m.r[1]) {')
        emit('    uint64_t word;')
        emit('    if (!m.read(m.r[6], 8, word) || !m.write(m.r[7], 8, word)) return;')
        emit('    const uint64_t step = (m.flags & 0x400) ? -8ULL : 8ULL;')
        emit('    m.r[6] += step; m.r[7] += step; m.r[1] -= 1;')
        emit('}')
        return out, [], None
    if op in ('lock cmpxchg', 'xchg'):
        require(len(args) == 2 and not i.prefix[2])
        dst, src = args
        require(dst.type == X86_OP_MEM and src.type == X86_OP_REG and src.size == dst.size)
        width = dst.size
        grant = f'uint64_t(addr), m.ram<true>(addr, {width})'
        rhs = reg(src.reg)
        emit(f'const auto addr = {address(dst)};')
        if op == 'lock cmpxchg':
            require(width in (4, 8) and i.bytes[0] == 0xf0 and i.modrm_offset == 3 + bool(i.rex))
            emit(f'uint{8*width}_t observed = m.r[0];')
            emit(f'if (!integer::locked_cmpxchg({grant}, observed, {rhs})) return;')
            emit(f'm.add(m.r[0], observed, {8*width}, true);')
            # EAX is written (and therefore zero-extended) only on failure.
            emit('if (!(m.flags & 64)) m.r[0] = observed;')
        else:
            require(width == 4 and not i.prefix[0] and i.modrm_offset == 1 + bool(i.rex))
            emit(f'uint32_t observed = {rhs};')
            emit(f'if (!integer::locked_xchg({grant}, observed)) return;')
            emit(f'{rhs} = observed;')
        return out, [end], None
    require(not i.prefix[0])

    def read(a):
        if a.type == X86_OP_IMM:
            return literal(a.imm)
        if a.type == X86_OP_REG:
            return f'({reg(a.reg)} & mask({8*a.size}))'
        require(a.type == X86_OP_MEM)
        emit(f'uint64_t value; if (!m.read({address(a)}, {a.size}, value)) return;')
        return 'value'

    def write(a, expr):
        if a.type == X86_OP_MEM:
            emit(f'if (!m.write({address(a)}, {a.size}, {expr})) return;')
            return
        require(a.type == X86_OP_REG)
        dst, bits = reg(a.reg), 8*a.size
        high = f'({dst} & ~mask({bits})) | ' if bits < 32 else ''
        emit(f'{dst} = {high}(({expr}) & mask({bits}));')

    if op == 'cwde':
        require(not args and not i.prefix[2])
        return ['m.r[0] = uint32_t(sext(m.r[0], 16));'], [end], None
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
    if op in ('lzcnt', 'tzcnt'):
        require(len(args) == 2 and bits in (16, 32, 64) and a.type == X86_OP_REG)
        src = args[1]
        require(src.size == a.size and src.type in (X86_OP_REG, X86_OP_MEM))
        # Capstone treats mandatory F3 as part of the opcode. Exclude BSR
        # and ambiguous combinations of legacy prefixes before the REX.
        prefix = bytes(i.bytes[:i.modrm_offset-2-int(bool(i.rex))])
        require(prefix in (b'\xf3', b'\x66\xf3', b'\xf3\x66'))
        if op == 'tzcnt':
            # The checked guest exposes BMI1. Never interpret plain BSF as TZCNT.
            require(prefix == b'\xf3' and bits == 64 and src.type == X86_OP_REG)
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
    if (op == 'movzx' and len(args) == 2 and args[1].type == X86_OP_REG and
            (name := i.reg_name(args[1].reg)) in HIGH_BYTES):
        require(not i.rex and bits in (16, 32))
        write(a, f'uint8_t(m.r[{HIGH_BYTES.index(name)}] >> 8)')
        return out, [end], None
    if op == 'bswap':
        require(len(args) == 1 and bits == 64 and a.type == X86_OP_REG and not i.prefix[2])
        write(a, f'__builtin_bswap64({read(a)})')
        return out, [end], None
    if op == 'div':
        require(len(args) == 1 and (bits != 16 or a.type == X86_OP_REG))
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
    if op == 'sbb':
        require(len(args) == 2 and a.type == X86_OP_REG and not i.prefix[2])
        b = args[1]
        require((bits == 32 and b.type == X86_OP_IMM and i.imm_size in (1, 4)) or
                (bits in (32, 64) and b.type == X86_OP_REG and b.size == a.size))
        emit(f'const uint64_t x = {read(a)}, y = uint{bits}_t({read(b)});')
        emit('const unsigned borrow = m.flags & 1;')
        emit('const uint64_t diff = x - y - borrow;')
        write(a, f'm.logic(diff, {bits})')
        # Compare before folding in the borrow to avoid a wrapped y + 1.
        emit('m.flags |= (x < y || (x == y && borrow)) | ((x ^ y ^ diff) & 16) | '
             f'((((x ^ y) & (x ^ diff)) >> {bits-1}) << 11 & 0x800u);')
        return out, [end], None
    if op == 'adc':
        require(len(args) == 2 and a.type == X86_OP_REG)
        b = args[1]
        require(bits == 32 or (bits == 64 and not i.prefix[2] and
                               b.type == X86_OP_IMM and i.imm_size in (1, 4)))
        emit(f'const uint64_t x = {read(a)};')
        rhs = f'sext({read(b)}, {8*i.imm_size})' if bits == 64 else f'uint32_t({read(b)})'
        emit(f'const uint64_t y = {rhs};')
        # Widen before adding so even UINT64_MAX + CF keeps its carry.
        wide = '__uint128_t' if bits == 64 else 'uint64_t'
        emit(f'const auto sum = {wide}(x) + y + (m.flags & 1);')
        emit('const uint64_t v = uint64_t(sum);')
        write(a, f'm.logic(v, {bits})')
        emit(f'm.flags |= unsigned(sum >> {bits}) | ((x ^ y ^ v) & 16) | '
             f'(((~(x ^ y) & (x ^ v)) >> {bits-1} & 1) << 11);')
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
            emit(f'if (!m.write({slot}, 8, {value})) return;')
            emit('m.r[4] -= 8;')
        return out, [end] if op == 'push' else [], None
    if a.type == X86_OP_MEM and op in ('add', 'sub', 'and', 'or', 'xor', 'inc', 'dec'):
        # Only unprefixed or operand-size-prefixed forms. LOCK, segments,
        # and address-size overrides were declined before reaching here.
        if op in ('inc', 'dec'):
            require(len(args) == 1 and bits in (16, 32, 64))
            result = f'm.add(value, 1, {bits}, {int(op == "dec")}, true)'
        else:
            require(len(args) == 2 and args[1].type in (X86_OP_REG, X86_OP_IMM))
            rhs = read(args[1])
            if op in ('add', 'sub'):
                result = f'm.add(value, {rhs}, {bits}, {int(op == "sub")})'
            else:
                sym = {'and': '&', 'or': '|', 'xor': '^'}[op]
                result = f'm.logic(value {sym} {rhs}, {bits})'
        emit(f'auto* p = m.ram<true>({address(a)}, {a.size}); if (!p) return;')
        emit(f'uint64_t value = 0; std::memcpy(&value, p, {a.size});')
        emit(f'value = {result};')
        emit(f'std::memcpy(p, &value, {a.size});')
        return out, [end], None
    if op == 'blsi':
        require(len(args) == 2 and all(x.type == X86_OP_REG and x.size == 4 for x in args))
        # VEX.NDD.LZ.0F38.W0, with only B and vvvv selecting registers.
        require(i.size == 5 and i.bytes[0] == 0xc4 and i.bytes[1] in (0xe2, 0xc2)
                and not (i.bytes[2] & 0x87))
        emit(f'const uint32_t src = uint32_t({read(args[1])});')
        emit('const uint32_t result = src & (0u - src);')
        write(a, 'result')
        emit('m.flags = (m.flags & ~0x8d5u) | (result ? 1u : 64u) | ((result >> 31) << 7);')
        return out, [end], None
    if op == 'mulx':
        require(i.size == 5 and i.bytes[0] == 0xc4 and (i.bytes[1] & 0x5f) == 0x42 and
                (i.bytes[2] & 0x87) == 0x83 and len(args) == 3 and
                all(x.type == X86_OP_REG and x.size == 8 for x in args))
        # Snapshot implicit RDX and the explicit multiplier first. If both
        # destinations coincide only the high half is architecturally visible.
        emit(f'const auto product = __uint128_t(m.r[2]) * {read(args[2])};')
        if args[1].reg != a.reg:
            write(args[1], 'uint64_t(product)')
        write(a, 'uint64_t(product >> 64)')
        return out, [end], None
    if op in ('shlx', 'shrx', 'sarx', 'andn', 'bextr', 'bzhi', 'rorx'):
        # VEX.L=0. BMI data and shift counts are GPRs, not XMM registers.
        require(len(args) == 3 and a.type == X86_OP_REG and bits in (32, 64))
        require(i.bytes[0] == 0xc4 and not any(i.prefix))
        ctrl = i.bytes[2]
        require((i.bytes[1] & 31) == (3 if op == 'rorx' else 2))
        require((ctrl & 7) == {'shlx': 1, 'sarx': 2, 'shrx': 3, 'rorx': 3}.get(op, 0))
        require(bool(ctrl & 128) == (bits == 64))
        src, sel = args[1:]
        if op == 'andn':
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
            if op in ('bzhi', 'bextr'):
                require(bits == 32 or src.type == X86_OP_REG)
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
            require(bits == (32 if op == 'btc' else 64) and not i.prefix[2] and
                    args[1].type == X86_OP_REG and args[1].size == a.size)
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
        require(len(args) == 1 and a.type == X86_OP_REG)
        value = read(a)
        write(a, f'~{value}' if op == 'not' else f'm.add(0, {value}, {bits}, true)')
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
    elif op == 'mul':
        require(len(args) == 1 and a.type == X86_OP_REG and bits == 64)
        require(i.size == 3 and i.bytes[0] in (0x48, 0x49))
        # The multiplier can alias either output. Match IMUL's undefined flags.
        emit(f'const auto product = __uint128_t(m.r[0]) * {read(a)};')
        emit('m.r[0] = m.logic(uint64_t(product), 64);')
        emit('m.r[2] = uint64_t(product >> 64);')
        emit('m.flags |= product >> 64 ? 0x801u : 0u;')
    elif op == 'imul':
        require(a.type == X86_OP_REG and bits in (16, 32, 64) and len(args) in (2, 3))
        require(len(args) == 2 or args[2].type == X86_OP_IMM)
        # Only the dword 0F AF [rip+disp] form is qualified.
        require(bits == 32 or len(args) != 2 or args[1].type != X86_OP_MEM or i.reg_name(args[1].mem.base) != 'rip')
        x, y = map(read, args[-2:])
        emit(f'int{bits}_t product;')
        emit(f'const bool overflow = __builtin_mul_overflow(int{bits}_t({x}), int{bits}_t({y}), &product);')
        # The checked FEX backend and Unicorn derive SF/ZF/PF from the low
        # product and clear AF even though x86 leaves these flags undefined.
        write(a, f'm.logic(uint64_t(product), {bits})')
        emit('m.flags |= overflow ? 0x801u : 0u;')
    elif op == 'idiv':
        require(len(args) == 1 and bits in (32, 64))
        emit(f'const int64_t divisor = int{bits}_t({read(a)});')
        if bits == 32:
            emit('const int64_t dividend = int64_t((m.r[2] << 32) | uint32_t(m.r[0]));')
        else:
            # Keep fast signed 64-bit division. A true 128-bit dividend exits.
            emit('const int64_t dividend = int64_t(m.r[0]);')
            emit('if (m.r[2] != uint64_t(dividend >> 63)) return;')
        emit('if (!divisor || (dividend == INT64_MIN && divisor == -1)) return;')
        emit('const int64_t quotient = dividend / divisor;')
        if bits == 32:
            emit('if (quotient != int32_t(quotient)) return;')
        emit(f'm.r[0] = uint{bits}_t(quotient);')
        emit(f'm.r[2] = uint{bits}_t(dividend % divisor);')
    elif op == 'rol':
        require(len(args) == 2 and a.type == X86_OP_REG)
        if bits == 32:
            require(args[1].type == X86_OP_REG and i.reg_name(args[1].reg) == 'cl')
            require(i.size == 2 or (i.size == 3 and i.bytes[0] in (0x40, 0x41)))
        else:
            require(bits in (8, 16) and args[1].type == X86_OP_IMM and i.imm_size == 1)
            require(i.modrm_offset == 1 + bool(i.rex) + (bits == 16))
        lane = byte_lane(i, a) if bits == 8 else None
        src = byte_read(lane) if lane else read(a)
        emit(f'const unsigned count = {read(args[1])} & 31;')
        emit(f'const auto result = std::rotl(uint{bits}_t({src}), count);')
        emit('if (count) {')
        emit('    const unsigned carry = result & 1;')
        emit(f'    m.flags = (m.flags & ~0x801u) | carry | (((result >> {bits-1}) ^ carry) << 11);')
        emit('}')
        if lane:
            emit(byte_write(lane, 'result'))
        else:
            write(a, 'result')
    elif op in ('shl', 'shr', 'sar'):
        require(len(args) == 2 and a.type == X86_OP_REG)
        b = args[1]
        require(b.type == X86_OP_IMM or (b.type == X86_OP_REG and i.reg_name(b.reg) == 'cl'))
        # The count masks to 5 bits even for byte and word operands.
        emit(f'const unsigned count = {read(b)} & {63 if bits == 64 else 31};')
        emit(f'const uint64_t old = {read(a)};')
        if op == 'shl':
            result, carry = 'old << count', f'(old >> (({bits} - count) & 63)) & 1'
        else:
            result = 'old >> count' if op == 'shr' else f'uint64_t(int{bits}_t(old) >> count)'
            source = f'uint64_t(int{bits}_t(old))' if op == 'sar' else 'old'
            carry = f'({source} >> ((count - 1) & 63)) & 1'
        emit(f'const uint64_t result = {result};')
        emit('if (count) {')
        emit(f'    m.logic(result, {bits});')
        emit(f'    const unsigned carry = {carry};')
        # As in the checked backend, OF compares the last two sign bits.
        prior = 'carry' if op == 'shl' else f'((old >> {bits-1}) & (count == 1))' if op == 'shr' else '0'
        overflow = '0' if op == 'sar' else f'({prior} ^ ((result >> {bits-1}) & 1))'
        emit(f'    m.flags |= carry | ({overflow} << 11);')
        emit('}')
        write(a, 'result')
    else:
        raise Unsupported()
    return out, [end], None
