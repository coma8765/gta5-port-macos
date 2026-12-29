"""Lower supported x87 and FP control encodings with exact runtime memory grants."""
from fex_regions_aot import REG, X86_OP_MEM, literal, require

OPS = frozenset("""
    fld fst fstp fxch fld1 fldz fild fisttp fistp
    fadd faddp fmul fmulp fsub fsubp fsubr fsubrp fdiv fdivp fdivr fdivrp
    fiadd fisub fchs fabs fprem1 fsqrt fscale frndint fxtract
    fucomi fucompi fcmovne fcmovnbe fcmove fcmovb fcmovu fcmovbe fcmovnb
    fldcw fnstcw fldenv fnstenv fnstsw fnclex emms wait
    fxsave fxrstor ldmxcsr stmxcsr vldmxcsr vstmxcsr
""".split())


def lower(i, operand=None):
    # Ranges inferred from decoder widths cannot authorize an FXSAVE or
    # FXRSTOR, and an x87 memory operation needs the guest address for FDP.
    require(operand is None and i.addr_size == 8 and not any(i.prefix))
    raw = bytes(i.bytes)
    op = i.mnemonic
    mr = i.modrm
    if op == 'wait' or op == 'emms':
        require(raw == (b'\x9b' if op == 'wait' else b'\x0f\x77'))
        opcode = raw[-1]
    else:
        prefix = raw[:i.modrm_offset]
        require(prefix)
        opcode = prefix[-1]
        if op.startswith('v'):
            # VEX.L, pp and encoded vvvv are reserved. Only VEX.0F AE /2,/3.
            require((prefix == b'\xc5\xf8\xae' or
                     (len(prefix) == 4 and prefix[0] == 0xc4 and prefix[1] & 0x9f == 0x81
                      and prefix[2:] == b'\x78\xae')) and (mr >> 3 & 7) in (2, 3))
        else:
            if 0x40 <= prefix[0] <= 0x4f:
                require(not (opcode == 0xae and mr >> 3 & 7 < 2 and prefix[0] & 8))
                prefix = prefix[1:]
            require(prefix == b'\x0f\xae' or (len(prefix) == 1 and 0xd8 <= opcode <= 0xdf))
            if op == 'fst':
                require(mr < 0xc0)
            if op == 'fistp':
                require(opcode == 0xdf)  # m64
            if op == 'fisttp':
                require(opcode in (0xdb, 0xdd))  # m32 or m64
            if op in ('fiadd', 'fisub'):
                require((opcode, mr >> 3 & 7) in ((0xde, 0), (0xda, 4)))

    def reg(r):
        name = i.reg_name(r)
        require(name in REG)
        return f'm.r[{REG[name]}]'

    end = i.address + i.size
    address = '0'
    if i.modrm_offset and mr < 0xc0:
        require(len(i.operands) == 1 and i.operands[0].type == X86_OP_MEM)
        x = i.operands[0].mem
        require(not x.segment)
        terms = [literal(x.disp)]
        if x.base:
            terms.append(literal(end) if i.reg_name(x.base) == 'rip' else reg(x.base))
        if x.index and i.reg_name(x.index) != 'riz':
            terms.append(f'{reg(x.index)} * {x.scale}')
        address = ' + '.join(terms)
    call = f'x87::native<0x{opcode:02x}, 0x{mr:02x}>(m, {literal(i.address)}, {address}, m.r[0], m.flags)'
    return [f'if (!{call}) return;'], [end], None
