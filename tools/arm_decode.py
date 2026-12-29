"""Retain the x86 facts needed after Capstone releases a decode buffer."""
from collections import namedtuple
from functools import cache

from capstone import CsInsn
from capstone.x86_const import X86_OP_REG, X86_OP_IMM, X86_OP_MEM

from fex_regions_aot import decoder


# Cap auxiliary tables even for a full decode budget of distinct encodings.
MAX_FORMS = 65536


_Memory = namedtuple('Memory', 'segment base index scale disp')
_Operand = namedtuple('Operand', 'type size reg imm mem')


def _operand(op):
    kind = op.type
    mem = None
    if kind == X86_OP_MEM:
        x = op.mem
        mem = _Memory(x.segment, x.base, x.index, x.scale, x.disp)
    return _Operand(kind, op.size, op.reg if kind == X86_OP_REG else None,
                    op.imm if kind == X86_OP_IMM else None, mem)


class Instruction(namedtuple('Instruction',
        'address bytes size id groups mnemonic prefix rex addr_size modrm disp '
        'modrm_offset imm_size operands access')):
    __slots__ = ()
    reg_name = staticmethod(cache(decoder.reg_name))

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
        self.forms = {}

    def __call__(self, raw, groups, branch):
        data = bytes(raw.bytes)[:raw.size]
        facts = self.forms.get(data)
        if facts is None:
            x = raw.detail.contents.arch.x86
            args = tuple(map(_operand, x.operands[:x.op_count]))
            access = tuple(map(tuple, _Borrowed(raw).regs_access()))
            facts = (raw.size, raw.id, tuple(groups), raw.mnemonic.decode('ascii'), bytes(x.prefix),
                     x.rex, x.addr_size, x.modrm, x.disp, x.encoding.modrm_offset,
                     x.encoding.imm_size, args, access)
            # Direct control transfers contain absolute targets derived from
            # this instruction's PC. Never intern those decoded operands.
            if not branch and len(self.forms) < MAX_FORMS:
                self.forms[data] = facts
        return Instruction(raw.address, data, *facts)
