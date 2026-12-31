"""Restartable x86-64 string instructions for the native dispatcher."""
from fex_regions_aot import literal, require


REPEATED = {
    'rep movsq': b'\xf3\x48\xa5',
    'rep stosb': b'\xf3\xaa',
    'rep stosd': b'\xf3\xab',
    'rep stosq': b'\xf3\x48\xab',
    'repe cmpsb': b'\xf3\xa6',
    'repe cmpsq': b'\xf3\x48\xa7',
}
OPS = REPEATED.keys() | {'cld'}


def lower(i, operand=None):
    op, end = i.mnemonic, i.address + i.size
    require(operand is None)
    if op == 'cld':
        require(i.bytes == b'\xfc')
        return ['m.flags = m.flags & ~0x400u;'], [end], None

    require(op in REPEATED and i.bytes == REPEATED[op])
    width = i.operands[0].size
    # Checked stepping charges one element per visit, then a zero-count
    # visit without memory access. A comparison mismatch exits immediately.
    out = [f'uint64_t target = m.r[1] ? {literal(i.address)} : {literal(end)};',
           'if (m.r[1]) {']
    store = op.startswith('rep stos')
    if store:
        out.append(f'    if (!m.write<{width}>(m.r[7], m.r[0])) return;')
    elif op == 'rep movsq':
        out.append('    uint64_t word;')
        out.append('    if (!m.read<8>(m.r[6], word) || !m.write<8>(m.r[7], word)) return;')
    else:
        out.append('    uint64_t src, dst;')
        out.append(f'    if (!m.read<{width}>(m.r[6], src) || !m.read<{width}>(m.r[7], dst)) return;')
        out.append(f'    if (m.add(src, dst, {width*8}, true)) target = {literal(end)};')
    out.append(f'    const uint64_t step = (m.flags & 0x400) ? -{width}ULL : {width}ULL;')
    if not store:
        out.append('    m.r[6] += step;')
    out.append('    m.r[7] += step; m.r[1] -= 1;')
    out.append('}')
    return out, [], None
