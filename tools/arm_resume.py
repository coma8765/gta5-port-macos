"""Share compiled instruction bodies across cold static block continuations."""
import re
from struct import Struct, pack

import native_graph_emit
import native_region
from fex_regions_aot import literal


# Substitute only the runtime values in lower()'s output. Template arguments
# (notably PageRead<Address, Ordinary>), widths and typed operands stay intact.
_VALUE = re.compile(r'0x(?<!fixed_read<0x)([0-9a-f]+)ULL|m\.r\[([0-9]+)\]')
_SITE = Struct('<IIII')
_RANK = Struct('<QI')


def _index(sites):
    """Rank occupied 64-byte chunks within pages, then sites within chunks."""
    # A 256 MiB image needs at most 768 KiB of directory. Empty chunks
    # cost no more space, even for widely separated library functions.
    pages, chunks = bytearray(), bytearray()
    previous = -1
    for pos, (offset, _, _, _) in enumerate(_SITE.iter_unpack(sites)):
        chunk = offset >> 6
        if chunk != previous:
            previous = chunk
            page = (chunk >> 6) * _RANK.size
            if page >= len(pages):
                pages.extend(bytes(page - len(pages)))
                pages.extend(_RANK.pack(0, len(chunks) // _RANK.size))
            pages[page + (chunk & 63) // 8] |= 1 << (chunk & 7)
            start = len(chunks)
            chunks.extend(_RANK.pack(0, pos))
        chunks[start + (offset & 63) // 8] |= 1 << (offset & 7)
    return pages, chunks


def _blob(name, data):
    # Self-contained fixture headers have no separate assembly step.
    yield f'static constexpr char {name}[] ='
    for start in range(0, len(data), 8192):
        yield r'"\x' + data[start:start+8192].hex(' ').replace(' ', r'\x') + '"'
    yield '"";'


def _tables(name, directory, **tables):
    if directory is None:
        for key, data in tables.items():
            yield from _blob(key, data)
        return

    # Keep packed bytes out of Clang's per-translation-unit source offsets.
    # The image base in name distinguishes libraries in the same worker.
    with (directory / 'resume_data.s').open('x') as out:
        # Large pointer-free payloads can push later __DATA_CONST fixups
        # past the segment's 16-bit chained-fixup page count.
        print('.section __PS5_RESUME,__const', file=out)
        for key, data in tables.items():
            symbol = f'ps5_{name}_{key}'
            with (directory / f'{key}.bin').open('xb') as payload:
                payload.write(data)
            print(f'.p2align 3\n.private_extern _{symbol}\n_{symbol}:', file=out)
            # Preserve the N+1 array extent, even for an empty operand table.
            print(f'.incbin "{key}.bin"\n.byte 0', file=out)
            yield f'extern "C" const char {symbol}[{len(data) + 1}];'
            yield f'static constexpr auto& {key} = {symbol};'


class Resumes:
    def __init__(self, blocks, shortcuts, pages, predicted, dispatch_stats, lower, verified_ret,
                 compact=frozenset()):
        self.blocks = blocks
        self.compact = compact
        self.shortcuts = shortcuts
        self.pages = pages
        self.predicted = predicted
        self.dispatch_stats = dispatch_stats
        self.lower = lower
        self.verified_ret = verified_ret
        # Only a proven block head can be a direct edge or a saved CALL hint.
        self.ordinals = {pc: j for j, pc in enumerate(blocks)}

    def _target(self, pc):
        return f'heads[{literal(self.ordinals[pc])}]'

    def _return(self, target, _):
        return 'return next;' if target == 'next' else 'return ' + self._target(int(target[1:])) + ';'

    def _edge(self, pc):
        target = self._target(pc) if pc in self.ordinals else 'nullptr'
        event = 'm.transfer(false); ' if self.dispatch_stats and pc not in self.ordinals else ''
        return f'm.commit({literal(pc)}, m.left - 1); {event}return {target};'

    def _body(self, i, body, edges, cc, last):
        # As with operand<true>, resume grants cover only the actual access.
        # No fused probe has run. A failed access leaves this instruction live.
        refuse = '{ m.refuse(m.pc, m.left); return nullptr; }'
        if options := self.shortcuts.get(i.address):
            lines = self.verified_ret('regs[4]', options, refuse, 'm.left - 1',
                                      self.dispatch_stats, tail=self._return)
            return '\n'.join(lines).replace('return;', 'return nullptr;')
        fixed = native_graph_emit.fixed_read(i)
        if fixed is not None and (fixed & ~4095) in self.pages:
            body, _, _ = self.lower(i, f'm.fixed_read<{literal(fixed)}, true>()')
        text = '\n'.join(body).replace('return;', refuse) + '\n'
        if not last:
            return text + '[[clang::musttail]] return advance(m, pos + 1);'
        if not edges:
            text += 'm.commit(target, m.left - 1);\n'
            if self.dispatch_stats:
                text += 'm.transfer(false);\n'
            if call := native_region.service_call(i):
                text += 'if (m.owned) ' + call + '\n'
            return text + 'return nullptr;'
        if cc is not None:
            return text + f'if (m.cond({cc})) {{ {self._edge(edges[0])} }}\n' + self._edge(edges[1])
        if i.mnemonic == 'call' and len(edges) == 2 and edges[1] in self.predicted:
            text += f'm.predict(m.r[4], {literal(edges[1])}, {self._target(edges[1])});\n'
        return text + self._edge(edges[0])

    def _plan(self):
        sites, values = bytearray(), bytearray()
        functions, cache = {}, {}
        base = min(self.blocks, default=0)

        def parameter(match):
            immediate, register = match.groups()
            arg = f'args[{len(constants)}]'
            constants.append(int(immediate, 16) if immediate else int(register))
            return arg if immediate else f'm.r[{arg}]'

        # An interior or short slice starts at an exact instruction. A row
        # stores the same remaining byte span as the original guarded entry.
        # Ordinary singleton heads need no resume code but retain ordinals.
        for pc in sorted(self.blocks):
            seq = self.blocks[pc]
            if len(seq) < 2 and pc not in self.compact:
                continue
            last = seq[-1][0]
            end = last.address + last.size
            for i, body, edges, cc in seq:
                code = self._body(i, body, edges, cc, i is last)
                if code not in cache:
                    constants = []
                    shared = _VALUE.sub(parameter, code)
                    cache[code] = functions.setdefault(shared, len(functions)), len(values)
                    values.extend(pack(f'<{len(constants)}Q', *constants))
                sites.extend(_SITE.pack(i.address - base, end - i.address, *cache[code]))
        return base, sites, values, functions

    def heads(self, name, *, linked, block=native_region.block_name):
        if linked:
            yield f'extern constexpr Block ps5_{name}_heads[] = {{'
        else:
            yield 'static constexpr Block heads[] = {'
        # Compact heads alias this image's resume function. Naming it
        # directly avoids quadratic alias conversion in large Clang initializers.
        for pc in self.ordinals:
            target = name if pc in self.compact else block(pc)
            yield f'  {target},'
        yield '};'

    def emit(self, name, *, directory=None, step_unit=None, mark=lambda stage: None):
        mark('planning')
        base, sites, values, functions = self._plan()
        mark('data')
        if not sites:
            return

        # The linked image owns these constants and function pointers.
        # Guest bytes never select either a handler or a C++ target address.
        linked = step_unit is not None
        namespace = f'ps5_{name}_continuations' if linked else 'continuations'
        if linked:
            yield f'extern const Block ps5_{name}_heads[{len(self.ordinals)}];'
            yield f'namespace {namespace} {{'
            yield f'static constexpr auto& heads = ps5_{name}_heads;'
        else:
            yield 'namespace { namespace continuations {'
            yield from self.heads(name, linked=False)
        pages, chunks = _index(sites)
        yield from _tables(name, directory, sites=sites, values=values, pages=pages, chunks=chunks)
        yield f'static constexpr unsigned rank_size = {_RANK.size};'
        yield f'static constexpr uint64_t base = {literal(base)};'
        yield f'static constexpr unsigned count = {len(sites) // _SITE.size};'
        mark('executable')
        yield """
static_assert(std::endian::native == std::endian::little);
struct Site { uint32_t offset, bytes, body, args; };
static_assert(sizeof(Site) * count + 1 == sizeof(sites));
static Site site(unsigned pos) {
    Site row;
    std::memcpy(&row, sites + sizeof(row) * pos, sizeof(row));
    return row;
}
struct Args {
    unsigned start;
    uint64_t operator[](unsigned i) const {
        uint64_t value;
        std::memcpy(&value, values + start + sizeof(value) * i, sizeof(value));
        return value;
    }
};
static Block advance(Machine&, unsigned);
"""
        linkage = '' if linked else 'static '
        for body, number in functions.items():
            yield f'{linkage}Block step{number}(Machine& m, unsigned pos) {{'
            if 'args[' in body:
                yield '  const Args args{site(pos).args};'
            if 'regs[' in body:
                yield '  auto* const regs = m.r;'
            yield '  ' + body.strip().replace('\n', '\n  ')
            yield '}'
        mark('data')
        if linked:
            print(f'namespace {namespace} {{', file=step_unit)
            for number in functions.values():
                print(f'Block step{number}(Machine&, unsigned);', file=step_unit)
            print('extern constexpr Block (*steps[])(Machine&, unsigned) = {', file=step_unit)
            for number in functions.values():
                print(f'  step{number},', file=step_unit)
            print('};\n}', file=step_unit)
            yield f'extern Block (*const steps[{len(functions)}])(Machine&, unsigned);'
        else:
            yield 'static constexpr Block (*steps[])(Machine&, unsigned) = {'
            for number in functions.values():
                yield f'  step{number},'
            yield '};'
        mark('executable')
        yield """
// A linear successor is linked only within the same admitted block.
static Block advance(Machine& m, unsigned pos) {
    const auto row = site(pos);
    m.commit(base + row.offset, m.left - 1);
    if (!m.left) return nullptr;
    [[clang::musttail]] return steps[row.body](m, pos);
}

// Each packed record has a 64-bit presence mask and the rank of its
// first member. The trailing string terminator is not a record.
template<size_t N>
static unsigned rank(const char (&table)[N], uint64_t index, uint64_t key) {
    if (index >= (N - 1) / rank_size) return UINT32_MAX;
    const auto* slot = table + index * rank_size;
    uint64_t mask;
    uint32_t first;
    std::memcpy(&mask, slot, sizeof(mask));
    std::memcpy(&first, slot + sizeof(mask), sizeof(first));
    const auto bit = uint64_t{1} << (key & 63);
    if (!(mask & bit)) return UINT32_MAX;
    return first + std::popcount(mask & (bit - 1));
}

static Block start(Machine& m) {
    const auto offset = m.pc - base;
    const auto chunk = rank(pages, offset >> 12, offset >> 6);
    const auto pos = rank(chunks, chunk, offset);
    if (pos >= count) return nullptr;
    const auto row = site(pos);
    if (base + row.offset != m.pc || !m.enter(m.pc, row.bytes, 1)) return nullptr;
    return steps[row.body](m, pos);
}"""
        yield f'}} // namespace {namespace}\n\n' if linked else '}} // namespace continuations\n\n'
        yield f'PS5_ARM_BLOCK void {name}(Machine& m) {{'
        if self.dispatch_stats:
            # A completed scalar service replaces the remaining quantum.
            # As in execute_resolved, subtract replenishment on both sides.
            yield '    const auto before = m.left - m.replenished;'
            yield f'    auto next = {namespace}::start(m);'
            yield '    if (m.links) m.links->transfers.resume_steps += before - (m.left - m.replenished);'
            yield '    if (next) {'
        else:
            yield f'\n    if (auto next = {namespace}::start(m)) {{\n'
        yield '        ' + native_region.tail('next', self.dispatch_stats)
        yield '    }\n}'
        mark('data')
