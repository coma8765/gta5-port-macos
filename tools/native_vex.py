"""Common operand checks and address expressions for static SIMD lowering."""
from fex_regions_aot import REG, X86_OP_IMM, X86_OP_MEM, X86_OP_REG, literal, require


class VectorOperands:
    def __init__(self, i, operand=None):
        self.i = i
        self.operand = operand
        self.end = i.address + i.size
        self.width = 16
        self.body = []

    def immediate(self):
        a = self.i.operands[-1]
        require(a.type == X86_OP_IMM and a.size == 1)
        return a.imm & 255

    def vector(self, a, size=None):
        size = size or self.width
        require(a.type == X86_OP_REG and a.size == size)
        name = self.i.reg_name(a.reg)
        require(name.startswith('ymm' if size == 32 else 'xmm') and 0 <= int(name[3:]) < 16)
        return int(name[3:])

    def gpr(self, reg):
        name = self.i.reg_name(reg)
        require(name in REG)
        return f'm.r[{REG[name]}]'

    def mem(self, a, size=4):
        require(a.type == X86_OP_MEM and a.size == size and not a.mem.segment)
        x = a.mem
        terms = [literal(x.disp)]
        if x.base:
            terms.append(literal(self.end) if self.i.reg_name(x.base) == 'rip' else self.gpr(x.base))
        # Capstone can spell an absent SIB index as the pseudo-register RIZ.
        if x.index and self.i.reg_name(x.index) != 'riz':
            terms.append(f'{self.gpr(x.index)} * {x.scale}')
        return self.operand or ' + '.join(terms)

    def memory(self, a, size, write=False, aligned=False):
        address = self.mem(a, size)
        if aligned:
            self.body.append(f'if (uint64_t({address}) & 15) return;')
        self.body.append(f'auto* p = m.ram<{str(write).lower()}>({address}, {size}); if (!p) return;')
        return 'p'

    def source(self, a, size=None):
        """Select a register or preflight an exact-width memory source."""
        size = size or self.width
        if a.type == X86_OP_MEM:
            return self.memory(a, size)
        return self.vector(a, max(size, 16))

    def finish(self, line):
        return [*self.body, line], [self.end], None


class Vex(VectorOperands):
    def __init__(self, i, operand=None):
        require(i.bytes[0] in (0xc4, 0xc5) and i.addr_size == 8 and not any(i.prefix))
        super().__init__(i, operand)
        self.vex3 = i.bytes[0] == 0xc4
        self.ctrl = i.bytes[2 if self.vex3 else 1]
        self.wide = int(bool(self.ctrl & 4))
        self.width = 32 if self.wide else 16
        self.w = self.vex3 and bool(self.ctrl & 128)
        self.table = i.bytes[1] & 31 if self.vex3 else 1
        self.opcode = i.bytes[3 if self.vex3 else 2]
        # VEX.X cannot extend a register operand in this encoding.
        require(not self.vex3 or i.bytes[1] & 64 or any(a.type == X86_OP_MEM for a in i.operands))

    def reserved(self):
        require((self.ctrl & 0x78) == 0x78)
