"""Decode a canonical legacy SIMD prefix without accepting VEX or EVEX."""
from fex_regions_aot import require
from native_vex import VectorOperands
import native_mmx
import native_sse_moves
import native_sse_packed
import native_sse_scalar

OPS = native_mmx.OPS | native_sse_moves.OPS | native_sse_packed.OPS.keys() | native_sse_scalar.OPS.keys()


class Legacy(VectorOperands):
    def __init__(self, i, operand=None):
        super().__init__(i, operand)
        require(i.addr_size == 8 and i.modrm_offset)
        raw = bytes(i.bytes[:i.modrm_offset])
        n = int(raw[0] in (0x66, 0xf2, 0xf3))
        if i.rex:
            require(raw[n] == i.rex)
            raw = raw[:n] + raw[n+1:]
        require(raw[n] == 0x0f)
        self.opcode = raw
        self.w = bool(i.rex & 8)


def lower(i, operand=None):
    v = Legacy(i, operand)
    if i.mnemonic in native_mmx.OPS and v.opcode.startswith(b'\x0f'):
        return native_mmx.lower(v)
    if i.mnemonic in native_sse_moves.OPS:
        return native_sse_moves.lower(v)
    if i.mnemonic in native_sse_packed.OPS:
        return native_sse_packed.lower(v)
    return native_sse_scalar.lower(v)
