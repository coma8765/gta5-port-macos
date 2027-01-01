"""Retain the x86 facts needed after Capstone releases a decode buffer."""
from collections import namedtuple
from functools import cache
from operator import attrgetter

from capstone import CsInsn
from capstone.x86_const import X86_OP_REG, X86_OP_IMM, X86_OP_MEM

from fex_regions_aot import decoder


# Cap auxiliary tables even for a full decode budget of distinct encodings.
MAX_FORMS = 65536


_Memory = namedtuple('Memory', 'segment base index scale disp')
_Operand = namedtuple('Operand', 'type size reg imm mem')


def _operand(op, registers):
    kind = op.type
    if kind == X86_OP_REG:
        key = op.reg, op.size
        operand = registers.get(key)
        if operand is None:
            operand = _Operand(kind, op.size, op.reg, None, None)
            if len(registers) < MAX_FORMS:
                registers[key] = operand
        return operand
    mem = None
    if kind == X86_OP_MEM:
        x = op.mem
        mem = _Memory(x.segment, x.base, x.index, x.scale, x.disp)
    return _Operand(kind, op.size, None, op.imm if kind == X86_OP_IMM else None, mem)


# Different immediates and displacements often have the same decode metadata.
# Compare the complete immutable form, including implicit register effects.
_Form = namedtuple('Form', 'size id groups mnemonic prefix rex addr_size modrm modrm_offset imm_size access')


class Instruction(namedtuple('Instruction', 'address bytes disp operands form')):
    __slots__ = ()
    reg_name = staticmethod(cache(decoder.reg_name))
    size = property(attrgetter('form.size'))
    id = property(attrgetter('form.id'))
    groups = property(attrgetter('form.groups'))
    mnemonic = property(attrgetter('form.mnemonic'))
    prefix = property(attrgetter('form.prefix'))
    rex = property(attrgetter('form.rex'))
    addr_size = property(attrgetter('form.addr_size'))
    modrm = property(attrgetter('form.modrm'))
    modrm_offset = property(attrgetter('form.modrm_offset'))
    imm_size = property(attrgetter('form.imm_size'))
    access = property(attrgetter('form.access'))

    def regs_access(self):
        return self.access


class _Borrowed(CsInsn):
    """Use Capstone's register query while the caller still owns the record."""

    def __init__(self, raw):
        self._cs = decoder
        self._raw = raw


class Snapshot:
    """Copy value fields only, sharing address-independent facts within one image."""

    def __init__(self):
        self.encodings = {}
        self.forms = {}
        self.registers = {}

    def __call__(self, raw, pc, groups, branch):
        if raw.address != pc:
            raise ValueError('static instruction address mismatch')
        data = bytes(raw.bytes)[:raw.size]
        facts = self.encodings.get(data)
        if facts is None:
            x = raw.detail.contents.arch.x86
            args = tuple(_operand(op, self.registers) for op in x.operands[:x.op_count])
            access = tuple(map(tuple, _Borrowed(raw).regs_access()))
            form = _Form(raw.size, raw.id, tuple(groups), raw.mnemonic.decode('ascii'), bytes(x.prefix),
                         x.rex, x.addr_size, x.modrm, x.encoding.modrm_offset, x.encoding.imm_size, access)
            if len(self.forms) < MAX_FORMS:
                form = self.forms.setdefault(form, form)
            else:
                form = self.forms.get(form, form)
            facts = data, x.disp, args, form
            # Branch operands can contain an absolute target derived from this PC.
            # Share the form above but never reuse those operands by encoding.
            if not branch and len(self.encodings) < MAX_FORMS:
                self.encodings[data] = facts
        return Instruction(pc, *facts)
