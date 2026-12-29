"""Prove optional static starts from one straight-line RX row at a time."""
from capstone.x86_const import (X86_INS_CALL, X86_INS_LEA, X86_INS_MOV, X86_INS_NOP,
                                X86_INS_XOR, X86_OP_IMM, X86_OP_MEM, X86_OP_REG, X86_REG_RIP)
from fex_regions_aot import REG, decoder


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
    if slot is not None and slot not in callbacks and base <= slot <= base + len(data) - 8:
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
    """Bind verified import slot -> argument register facts for one image."""
    callbacks = dict(callbacks)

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
            register = callbacks.get(slot)
            if register:
                if values is None:
                    values = _arguments(data, base, body, callbacks)
                address = values.get(REG[register])
                if address is not None and base <= address < end:
                    yield address - base, 'thread' if register == 'rdx' else 'callback'

    return provide
