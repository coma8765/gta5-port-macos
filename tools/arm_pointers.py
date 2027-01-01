"""Prove optional static starts from one straight-line RX row at a time."""
from typing import NamedTuple

from capstone.x86_const import (X86_INS_CALL, X86_INS_LEA, X86_INS_MOV, X86_INS_NOP,
                                X86_INS_XOR, X86_OP_IMM, X86_OP_MEM, X86_OP_REG, X86_REG_RIP)
from fex_regions_aot import REG, decoder


# The extractor identifies the declared import, never a mutable slot value.
CALLBACK_REGISTERS = {'qsort': 'rcx', 'bsearch': 'r8', 'atexit': 'rdi', 'cxa_atexit': 'rdi',
                      'thread_create': 'rdx', 'posix_thread_create': 'rdx'}
_LEGACY = {'rcx', 'rdi', 'rdx'}


class Callback(NamedTuple):
    """RX-relative discovery evidence, never permission to invoke the target."""
    kind: str
    target: int
    site: int


def _rip(insn, operand):
    if (operand.type == X86_OP_MEM and operand.size == 8 and
            operand.mem.base == X86_REG_RIP and not operand.mem.index and
            not operand.mem.segment and insn.addr_size == 8):
        return insn.address + insn.size + operand.mem.disp


def _value(data, base, insn, operand, values, callbacks):
    if operand.type == X86_OP_REG and operand.size == 8:
        return values.get(REG.get(insn.reg_name(operand.reg)))
    # Only the immutable, file-backed RX snapshot proves a pointer value.
    slot = _rip(insn, operand)
    if slot is not None and base <= slot <= base + len(data) - 8:
        # An unaligned load can also partially overlap an import word.
        if callbacks and any(start in callbacks for start in range(slot-7, slot+8)):
            return None
        return int.from_bytes(data[slot-base:slot-base+8], 'little')


def _arguments(data, base, body, callbacks):
    values = {}
    for insn in body:
        if insn.id == X86_INS_NOP:
            continue
        # Unknown effects (including stores and implicit writes) kill all
        # facts. A partial write may alias a full register, even through AH.
        if (insn.id not in (X86_INS_LEA, X86_INS_MOV, X86_INS_XOR) or
                any(insn.prefix) or len(insn.operands) != 2):
            values.clear()
            continue
        dst, src = insn.operands
        dest = REG.get(insn.reg_name(dst.reg)) if dst.type == X86_OP_REG else None
        if dest is None:
            values.clear()
            continue
        value = None
        if dst.size == 8:
            if insn.id == X86_INS_LEA:
                value = _rip(insn, src)
            elif insn.id == X86_INS_MOV:
                value = _value(data, base, insn, src, values, callbacks)
        values[dest] = value
    return values


def _thunk(data, base, target):
    # Match exactly JMP [RIP+disp32]. Never read a mutable import slot.
    if target is not None and base <= target <= base + len(data) - 6:
        pos = target - base
        if data[pos:pos+2] == b'\xff\x25':
            return target + 6 + int.from_bytes(data[pos+2:pos+6], 'little', signed=True)


def pointers(callbacks):
    """Old register-only snapshots can propose starts but cannot attest a kind."""
    callbacks = dict(callbacks)
    if any(kind not in CALLBACK_REGISTERS and kind not in _LEGACY for kind in callbacks.values()):
        raise ValueError('unknown callback import')

    def provide(data, base, rows):
        end = base + len(data)
        for row in rows:
            if 'branch' in row:
                branch = row['branch']
                if not branch or branch[0] != X86_INS_CALL:
                    continue
                target = branch[1]
                # A direct call can only propose an argument to a known PLT thunk.
                if target is not None and _thunk(data, base, target) not in callbacks:
                    continue
            code = list(decoder.disasm(bytes.fromhex(row['hex']), row['pc']))
            if not code:
                continue
            *body, call = code
            if call.id != X86_INS_CALL or any(call.prefix) or len(call.operands) != 1:
                continue
            arg, = call.operands
            values = None
            slot = _rip(call, arg)
            if arg.type == X86_OP_IMM:
                target = arg.imm
            else:
                values = _arguments(data, base, body, callbacks)
                target = _value(data, base, call, arg, values, callbacks)
                if target is not None and base <= target < end:
                    yield target - base, 'pointer'
            if (thunk := _thunk(data, base, target)) is not None:
                slot = thunk
            kind = callbacks.get(slot)
            if kind:
                register = CALLBACK_REGISTERS.get(kind, kind)
                if values is None:
                    values = _arguments(data, base, body, callbacks)
                address = values.get(REG[register])
                if address is not None and base <= address < end:
                    offset = address - base
                    if kind in CALLBACK_REGISTERS:
                        rows.callbacks[offset].add(Callback(kind, offset, call.address - base))
                    yield offset, 'thread' if register == 'rdx' else 'callback'

    return provide
