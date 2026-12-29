"""Lower guest cache operations over ordinary serialized RAM."""
from fex_regions_aot import X86_OP_MEM, require


HINTS = frozenset(('prefetchnta', 'prefetcht0', 'prefetcht1', 'prefetcht2', 'prefetchw'))
OPS = HINTS | {'clzero', 'clflush', 'clwb'}


def lower(i, address):
    end = i.address + i.size
    if i.mnemonic == 'clzero':
        # Address-size override uses EAX. No part of a denied line is zeroed.
        require(not i.operands and bytes(i.bytes) in (b'\x0f\x01\xfc', b'\x67\x0f\x01\xfc'))
        source = 'uint32_t(m.r[0])' if i.addr_size == 4 else 'm.r[0]'
        return [f'auto* line = m.ram<true>({source} & ~63ULL, 64); if (!line) return;',
                'std::memset(line, 0, 64);'], [end], None

    require(i.addr_size == 8 and len(i.operands) == 1)
    mem = i.operands[0]
    require(mem.type == X86_OP_MEM and mem.size == 1 and not mem.mem.segment)
    prefix = bytes(i.bytes[:i.modrm_offset - 2 - bool(i.rex)])
    require(prefix == (b'\x66' if i.mnemonic == 'clwb' else b''))
    if i.mnemonic in HINTS:
        # Hints retire even when the entire target is unmapped.
        return [], [end], None
    # No persistent storage or separate CPU data cache is exposed. Check
    # the addressed byte for read permission without loading or storing it.
    require(i.mnemonic in ('clflush', 'clwb'))
    return [f'if (!m.ram<false>({address(mem)}, 1)) return;',
            '__atomic_thread_fence(__ATOMIC_SEQ_CST);'], [end], None
