"""Emit private ARM64 compilation input from a reduced N0 profile or raw executable range."""
import argparse
import hashlib
import json
import os
import time
from bisect import bisect_right
from dataclasses import dataclass
from functools import lru_cache
from itertools import chain
from pathlib import Path
from sys import intern

from capstone import CS_GRP_BRANCH_RELATIVE
from capstone.x86_const import X86_OP_IMM, X86_REG_RIP

from arm_decode import MAX_FORMS
from fex_regions_aot import (decoder, REG, LIMIT, RETURNS, valid_text_range, literal, Unsupported, require,
                             X86_OP_MEM, X86_OP_REG)
from native_integer import lower as integer
from native_fp import lower as floating
import graph_scalar
import native_legacy
import native_masked
import native_moves
import native_packed
import native_frame
import native_region
import native_strings
import native_x87


# The checked engine owns exception delivery, guest feature queries and
# wait policy. None of these sites may appear in a native instruction span.
CHECKED_EXITS = frozenset(('ud2', 'cpuid', 'int', 'int3', 'hlt', 'xgetbv', 'monitorx', 'mwaitx',
                           # SHA is absent from guest CPUID. The checked CPU raises #UD.
                           'sha256msg1', 'sha256msg2', 'sha256rnds2'))


def lower(i, operand=None):
    if i.mnemonic in CHECKED_EXITS:
        raise Unsupported
    if i.mnemonic in native_x87.OPS:
        return native_x87.lower(i, operand)
    if not i.mnemonic.startswith('v'):
        if i.mnemonic in native_legacy.OPS and i.modrm_offset:
            return native_legacy.lower(i, operand)
        return integer(i, operand)
    if i.mnemonic in native_moves.OPS:
        return native_moves.lower(i, operand)
    if i.mnemonic in native_masked.OPS:
        return native_masked.lower(i, operand)
    if i.mnemonic in native_packed.OPS:
        return native_packed.lower(i, operand)
    return floating(i, operand)


@dataclass(frozen=True)
class Candidate:
    offset: int
    data: bytes
    sources: tuple[str, ...]
    weight: int | None


def ranked_rows(rows, count):
    if any(type(r.get('retired')) is not int or r['retired'] < 0 for r in rows):
        raise ValueError('invalid measured weight')
    return sorted(rows, key=lambda r: -r['retired'])[:count]


def candidates(rows, count, *, image=None):
    """Normalize selected shapes relative to RX (or the first legacy span)."""
    # Keep the stable trained cut before coalescing duplicate publications.
    # Static discovery always contributes its entire worklist.
    if any('retired' in r for r in rows):
        rows = ranked_rows(rows, count)
    elif any(not r.get('sources') for r in rows):
        raise ValueError('missing candidate provenance')
    base = image.base if image else min((r['pc'] for r in rows), default=0)
    unique = {}
    for row in rows:
        pc, data = row['pc'], bytes.fromhex(row['hex'])
        if (type(pc) is not int or not 0 < pc < LIMIT or pc+len(data) > LIMIT
                or (image and not image.match(pc, data))):
            raise ValueError('invalid executable range')
        key = pc-base, data
        sources, _ = unique.setdefault(key, (set(), row.get('retired')))
        sources.update(row.get('sources', ('profile',)))
    # Compare each overlap with the furthest reaching prior span.
    anchor, prior = 0, b''
    result = []
    for (offset, data), (sources, weight) in sorted(unique.items()):
        pos = offset-anchor
        overlap = min(len(data), len(prior)-pos)
        if overlap > 0 and prior[pos:pos+overlap] != data[:overlap]:
            raise ValueError('conflicting instruction bytes')
        if pos+len(data) > len(prior):
            anchor, prior = offset, data
        result.append(Candidate(offset, data, tuple(sorted(sources)), weight))
    return base, result


@dataclass(frozen=True, slots=True)
class Instruction:
    """Keep only immutable decode inputs and common control-flow fields."""
    address: int
    bytes: bytes
    mnemonic: str

    @property
    def size(self):
        return len(self.bytes)

    # Emission revisits operands several times within a 64-instruction
    # block. Key on the full snapshot so separate images can reuse PCs.
    @lru_cache(maxsize=64)
    def detail(self):
        insn = next(decoder.disasm(self.bytes, self.address, 1), None)
        if not insn or insn.size != self.size or insn.mnemonic != self.mnemonic:
            raise ValueError('inconsistent instruction decode')
        return insn

    def __getattr__(self, name):
        return getattr(self.detail(), name)


def decoded_shape(shape, pc, instructions):
    if instructions is None:
        yield from decoder.disasm(shape.data, pc)
        return
    # A later split may shorten a row. Reuse only complete instructions
    # whose bytes still match the exact publication, including checked gaps.
    offset = 0
    while offset < len(shape.data):
        i = instructions.get(pc)
        if (i is None or i.address != pc or i.size <= 0 or
                shape.data[offset:offset+i.size] != i.bytes):
            raise ValueError('stale static instruction')
        yield i
        pc += i.size
        offset += i.size


def ordered_sites(sizes, targets):
    """Validate all decoded intervals, including sites that did not lower."""
    sites = sorted(sizes)
    end = 0
    for pc in sites:
        if pc < end:
            raise ValueError('overlapping instructions')
        end = pc + sizes[pc]

    # Disjoint intervals leave only the predecessor to check for targets
    # that are not themselves decoded starts (including empty publications).
    for target in targets:
        if target in sizes:
            continue
        index = bisect_right(sites, target)
        if index:
            pc = sites[index - 1]
            if target < pc + sizes[pc]:
                raise ValueError('overlapping instructions')
    return sites


def inventory(rows, count, *, allow_empty=False, image=None, stats=None, instructions=None):
    checked = dict(ud2=0, cpuid=0)
    base, shapes = candidates(rows, count, image=image)
    code, starts, observed = {}, set(), set()
    # Decode each publication separately so a short tail cannot borrow
    # bytes from a gap. Checked instructions reserve their boundaries too.
    sizes, targets, bodies = {}, set(), {}
    for shape in shapes:
        entry = base + shape.offset
        observed.add(entry)
        if shape.weight is None:
            starts.add(entry)
        for i in decoded_shape(shape, entry, instructions):
            pc = i.address
            if pc in sizes:
                continue
            sizes[pc] = i.size
            if CS_GRP_BRANCH_RELATIVE in i.groups:
                args = i.operands
                if len(args) == 1 and args[0].type == X86_OP_IMM:
                    targets.add(args[0].imm)
            end = pc + i.size
            if instructions is not None and i.bytes in bodies:
                code[pc] = (i, bodies[i.bytes], [end], None)
                continue
            try:
                body, edges, cc = lower(i)
            except Unsupported:
                if i.mnemonic in CHECKED_EXITS:
                    checked[i.mnemonic] = checked.get(i.mnemonic, 0) + 1
                starts.add(end)
                continue
            instruction = i if instructions is not None else Instruction(pc, bytes(i.bytes), intern(i.mnemonic))
            code[pc] = (instruction, body, edges, cc)
            if i.mnemonic in native_strings.REPEATED:
                starts.add(pc)  # A fault or budget cut can resume the same REP.
            if edges != [end] or i.mnemonic == 'jmp':
                starts.update(edges)
                starts.add(end)
            elif (instructions is not None and cc is None and len(bodies) < MAX_FORMS and
                  i.mnemonic not in native_x87.OPS and
                  not any(a.type == X86_OP_MEM and a.mem.base == X86_REG_RIP for a in i.operands)):
                # Only straight-line, location-independent bodies are reusable.
                bodies[i.bytes] = body
    del shapes, bodies
    targets.update(observed)
    sites = ordered_sites(sizes, targets)
    if stats is not None:
        stats.update(lowered=len(code), **checked,
                     unsupported=len(sizes)-len(code)-sum(checked.values()))
    del sizes, targets
    if not code and not allow_empty:
        raise ValueError('no compilable entries')
    blocks = {}
    spans = []
    end = 0
    for pc in sites:
        item = code.get(pc)
        if item is None:
            continue
        i = item[0]
        if pc != end:
            spans.append((pc, bytearray()))
        if pc != end or pc in starts or len(block) == 64:
            block = blocks[pc] = []
        block.append(item)
        spans[-1][1].extend(i.bytes)
        end = pc+i.size
    return blocks, spans, observed


def continuations(blocks):
    # A guessed return continuation only selects a shortcut. RET still
    # reads the actual slot and compares it before taking a direct edge.
    targets = {}
    for seq in blocks.values():
        i, _, edges, _ = seq[-1]
        if i.mnemonic != 'call' or len(edges) != 2 or edges[1] not in blocks:
            continue
        todo, seen = [edges[0]], set()
        while todo and len(seen) < 64:
            pc = todo.pop()
            if pc not in blocks or pc in seen:
                continue
            seen.add(pc)
            last, _, out, _ = blocks[pc][-1]
            if last.mnemonic in RETURNS:
                targets.setdefault(last.address, set()).add(edges[1])
            elif last.mnemonic == 'call':
                todo.append(last.address + last.size)
            else:
                todo.extend(out)
    return targets


def writes_memory(op, index):
    # Capstone's access tags omit writes for some read-modify-write forms.
    return (index == 0 and not native_region.address_only(op) and
            op not in ('cmp', 'test', 'bt', 'idiv', 'div', 'mul', 'imul', 'jmp', 'clflush', 'clwb'))


def fuse(seq, stack_singles=False, *, data_singles=False, join_data=False):
    """Group fixed offsets from an unchanged GPR. Never infer alias freedom."""
    # Track ordinary PUSH/POP changes algebraically. Close a group on
    # any explicit register use (even a read) or implicit clobber. REG
    # canonicalizes partial registers, including ESP, BP and SPL.
    active, groups = {}, []
    # Explicit reads split groups without changing the base definition.
    ranges = {4: [], 5: []}
    delta = 0
    for j, (i, body, *_) in enumerate(seq):
        op, args = i.mnemonic, i.operands
        mem = [(k, a) for k, a in enumerate(args) if a.type == X86_OP_MEM]
        base = None
        stack = native_region.stack_delta(i)
        if stack and not mem:
            write = op in ('push', 'call')
            base, disp, width = 4, -8 if write else 0, 8
        elif not stack and native_region.fixed_access(op) and len(mem) == 1:
            k, a = mem[0]
            x = a.mem
            if x.base and not x.index and not x.segment and i.addr_size == 8:
                base = REG.get(i.reg_name(x.base))
                disp, width = x.disp, a.size
                write = writes_memory(op, k)
        if base is not None:
            pos = disp + (delta if base == 4 else 0)
            group = active.get(base)
            if not group or max(group['end'], pos+width) - min(group['start'], pos) > 256:
                group = active[base] = dict(base=base, start=pos, end=pos+width,
                                            write=False, uses=[])
                if join_data and base not in ranges:
                    ranges[base] = []
                groups.append((group, ranges.get(base)))
            group['start'] = min(group['start'], pos)
            group['end'] = max(group['end'], pos + width)
            group['write'] |= write
            group['uses'].append((j, disp, pos, width))
        changed = {REG.get(i.reg_name(r)) for r in i.regs_access()[1]}
        if (op.startswith('lock ') or op == 'xchg' or
                (args and args[0].type == X86_OP_REG and args[0].size == 1)):
            # Include implicit mismatch outputs and the parents of AH..BH,
            # which are missing from Capstone's canonical register writes.
            writes = native_region.modified(i, body)
            changed.update(k for k in range(16) if writes & (1 << k))
        explicit = {REG.get(i.reg_name(a.reg)) for a in args if a.type == X86_OP_REG}
        if stack:
            # Dual accesses (PUSH/CALL [mem]) still change the stack.
            delta += stack
            changed.discard(4)
            explicit.discard(4)
        for reg in changed | explicit:
            active.pop(reg, None)
            if reg in ranges and (reg in changed or native_region.modified(i, body) & (1 << reg)):
                ranges[reg] = []

    # Wait for the last use and rights of each group. Only retryable data
    # probes may widen. Keep the same span limit and never bridge a gap
    # or ask a read-only group for write access.
    retained = []
    for group, prior in groups:
        if prior is None:
            retained.append(group)
            continue
        if group['base'] not in (4, 5):
            if prior:
                proof = prior[-1]
                lo = min(proof['start'], group['start'])
                hi = max(proof['end'], group['end'])
                if (proof['write'] == group['write'] and hi - lo <= 256 and
                        proof['start'] <= group['end'] and group['start'] <= proof['end']):
                    proof.update(start=lo, end=hi, joined=True)
                    proof['uses'].extend(group['uses'])
                    continue
            prior.append(group)
            retained.append(group)
            continue
        for proof in reversed(prior):
            if (proof['start'] <= group['start'] and group['end'] <= proof['end']
                    and (proof['write'] or not group['write'])):
                proof['uses'].extend(group['uses'])
                break
        else:
            prior.append(group)
            retained.append(group)
    return [g for g in retained if len(g['uses']) >= 2 or
            (stack_singles if g['base'] in (4, 5) else data_singles)]


def bind(seq, resume, *, data=False, retry=None):
    """Ordinary callers supply a set to collect probes requiring ordered retry."""
    guards, operands = {}, {}
    for g in fuse(seq, stack_singles=True, join_data=data and retry is not None):
        j, disp, pos, _ = g['uses'][0]
        name = f'window{j}'
        lo, reg, write = g['start'], g['base'], int(g['write'])
        # Guest arithmetic is modulo 2^64. A successful full-width RAM
        # check proves each nonnegative offset fits in that same object.
        addr = f'regs[{reg}] + {literal(disp + lo - pos)}'
        ram = f'stack_ram<{write}, {int(reg == 5)}>' if reg in (4, 5) else f'ram<{write}>'
        size = g['end'] - lo
        affine = data and reg not in (4, 5)
        if affine:
            guards[j] = name, f'm.affine_ram<{write}>(regs[{reg}], {lo}LL, {size})'
            if g.get('joined'):
                retry.add(j)
        else:
            # Distinguish graph admissions from singleton and fused group checks.
            uses = f", {len(g['uses'])}" if data and reg in (4, 5) else ''
            guards[j] = name, f'm.{ram}({addr}, {size}{uses})'
        helper = 'affine_operand' if affine else 'operand'
        for k, d, p, width in g['uses']:
            addr = f'regs[{reg}] + {literal(d)}'
            operands[k] = f'm.{helper}<{resume}>({addr}, {name}, {p-lo}, {width}, {write})'
    return guards, operands


def verified_ret(slot, options, refusal, remaining, dispatch_stats, *, tail=native_region.tail):
    """RET to a compiled continuation in this validated immutable epoch."""
    # Only inventory-produced block entries can be predicted. The ordinary
    # slot read is authoritative, including a pivot or a changed target.
    yield f'uint64_t target; if (!m.read<8>({slot}, target)) {refusal}'
    if len(options) > 4:
        yield 'if (auto next = m.recall(regs[4], target)) {'
        yield f'  regs[4] += 8; m.commit(target, {remaining});'
        yield '  ' + tail('next', dispatch_stats)
        yield '}'
    else:
        for pc in sorted(options):
            yield f'if (target == {literal(pc)}) {{'
            yield f'  regs[4] += 8; m.commit(target, {remaining});'
            yield '  ' + tail(f'b{pc}', dispatch_stats)
            yield '}'
    # Without an exact match, require the ordinary canonical address and
    # executable mapping before committing anything, including RSP.
    yield f'if (!target || target >= (1ULL << 47) || !m.memory.text(target)) {refusal}'
    yield f'regs[4] += 8; m.commit(target, {remaining});'
    yield native_region.tail(None, dispatch_stats)


def page_plan(pages, storage):
    yield '#if defined(PS5_ARM_FIXED_PAGES) || (defined(PS5_ARM_MEMORY_STATS) && !defined(PS5_ARM_NATIVE_REGISTRY))'
    yield '#define PS5_ARM_FIXED_READ_PLAN 1'
    addresses = ', '.join(map(literal, pages))
    yield f'{storage} constexpr std::array<uint64_t, {len(pages)}> fixed_read_pages{{{addresses}}};'
    yield '#endif'


def emit(blocks, spans, observed, regions=None, graphs=(), *, shortcuts=None,
         compiled_services=False, dispatch_stats=False, stack=False, offsets=None, call_events=False,
         warm=None, warm_fallback_only=False, lazy_flags=False, edge_accounting=False,
         flag_flow=False, frame_offsets=False, data_offsets=False, state_transfer=False, bridges=(),
         arm_runtime=False, image=None, units=None, resume_all=False, mark=lambda stage: None):
    mark('data')
    if state_transfer and (offsets is None or regions):
        raise ValueError('state transfer requires graph offsets without regions')
    if data_offsets and offsets is None:
        raise ValueError('data offsets require graph offsets')
    if frame_offsets and offsets is None:
        raise ValueError('frame offsets require graph offsets')
    if call_events:
        if not arm_runtime or regions or units:
            raise ValueError('call audit requires a trained graph owner')
        yield '#define PS5_ARM_CALL_PLAN 1'
    linkage = "" if units else "static "
    combined = units is not None and units.pages is not None
    # Keep the capability in the preamble, before variable-length warm data.
    if arm_runtime:
        if image is None:
            raise ValueError('missing native image')
        base, raw = image
        size = len(raw)
        if not valid_text_range(base, size):
            raise ValueError('invalid native image range')
        digest = ','.join(map(str, hashlib.sha256(raw).digest()))
        yield '#define PS5_ARM_OWNER_GRAPHS 2'
        if combined and units.library:
            # Bind the digest of the exact snapshot used for discovery and lowering.
            units.stream = units.owner
            yield f'static constexpr Image library_{base}{{{literal(base)}, {size}ULL, {{{digest}}}}};'
            units.stream = units.shared
        else:
            yield f'#define PS5_ARM_IMAGE_RANGE {literal(base)}, {size}ULL'
            yield '#define PS5_ARM_PROGRAM_ABI 1'
            yield '#define PS5_ARM_GENERATOR_VERSION 1'
            yield f'#define PS5_ARM_IMAGE_SHA256 {{{digest}}}'
    if dispatch_stats:
        yield '#define PS5_ARM_DISPATCH_PLAN 1'
    # A short quantum can stop at any lowered instruction. Static discovery
    # has no observed interior PCs, so use the same resume body as a trained
    # block with an observed cut. Never publish intervening bytes or gaps.
    shared_resume = f'r{base}' if units else None
    compact = units.compact if units else ()
    linked = units is not None and units.entries is not None
    if linked:
        units.entries.add(base, size, blocks, compact)
        split_blocks = {pc for pc, seq in blocks.items() if len(seq) > 1}
    else:
        entrypoints, split_blocks = {}, set()
        for pc, seq in blocks.items():
            entrypoints[pc] = f'b{pc}'
            if len(seq) > 1 and (resume_all or any(i.address in observed for i, *_ in seq[1:])):
                split_blocks.add(pc)
                for i, *_ in seq[1:]:
                    entrypoints[i.address] = shared_resume or f'r{pc}'
    if warm is not None:
        if warm_fallback_only:
            warm = [pc for pc in warm if pc not in entrypoints]
        print('embedded fallback hints', len(warm))
        if warm:
            yield '#define PS5_ARM_WARM_SITES 1'
            yield 'static constexpr uint64_t warm_sites[] = {'
            for pc in warm:
                yield f'  {literal(pc)},'
            yield '};'
    yield '// Generated private code. Do not commit.'
    if data_offsets:
        yield '#define PS5_ARM_DATA_OFFSETS 1'
    if units:
        units.stream = units.owner
    if linked:
        if spans:
            payload = units.span_data.add(units.table_directory, base, size, spans)
            yield f'extern "C" const uint8_t {payload.symbol}[{payload.size}];'
    else:
        # Standalone fixtures have no assembly step.
        for j, (_, data) in enumerate(spans):
            yield f'static constexpr uint8_t bytes_{j}[] = {{' + ','.join(map(str, data)) + '};'
        yield 'static constexpr Span spans[] = {'
        for j, (pc, _) in enumerate(spans):
            yield f'  {{{literal(pc)}, bytes_{j}}},'
        yield '};'
    if units:
        units.stream = units.shared
        if split_blocks or compact:
            yield f'PS5_ARM_BLOCK void {shared_resume}(Machine&);'
    for pc in blocks:
        if pc in compact:
            yield f'inline constexpr Block b{pc} = {shared_resume};'
        else:
            yield f'{linkage}PS5_ARM_BLOCK void b{pc}(Machine&);'

    def go(target):
        return native_region.tail(f'b{target}' if target in blocks else None, dispatch_stats)

    mark('planning')
    if shortcuts is None:
        shortcuts = continuations(blocks)
    # Dispatcher::validate checks these executable spans byte-for-byte.
    # Every shortcut must be covered by that proof, including the target
    # placed in a host hint by a direct CALL. No hint crosses a dispatch.
    starts = [pc for pc, _ in spans]
    for pc in {pc for options in shortcuts.values() for pc in options}:
        index = bisect_right(starts, pc) - 1
        if index < 0 or not 0 < pc < LIMIT or pc - starts[index] >= len(spans[index][1]):
            raise ValueError('unvalidated return continuation')
    # More than four candidates would otherwise miss the direct ladder.
    predicted = {ret for options in shortcuts.values() if len(options) > 4 for ret in options}
    mark('executable')
    regions = regions or {}
    for pc, path in regions.items():
        if not 4 <= len(path) <= 16 or pc != path[0]:
            raise ValueError('invalid region')
        for target in path:
            j = bisect_right(starts, target) - 1
            if j < 0 or target - starts[j] >= len(spans[j][1]):
                raise ValueError('unvalidated region entry')
        yield from native_region.emit(path, blocks, bind, lower, fuse, compiled_services=compiled_services,
                                      dispatch_stats=dispatch_stats)
    import native_graph_emit
    graphs = tuple(graphs)
    graph_roots = set()
    for ordinal, graph in enumerate(graphs, 1):
        import native_graph
        native_graph.validate(graph, blocks, spans, starts, shortcuts)
        for k in graph.roots:
            pc = graph.nodes[k].pc
            if pc in graph_roots or pc in regions:
                raise ValueError('duplicate graph entry')
            graph_roots.add(pc)
        if units:
            units.function(graph=True)
        yield from native_graph_emit.emit(graph, blocks, bind, lower, fuse, compiled_services=compiled_services,
                                          arm_runtime=arm_runtime, ordinal=ordinal, linkage=linkage, call_events=call_events,
                                          dispatch_stats=dispatch_stats,
                                          stack=stack, offsets=offsets,
                                          lazy_flags=lazy_flags, edge_accounting=edge_accounting,
                                          flag_flow=flag_flow, frame_offsets=frame_offsets,
                                          data_offsets=data_offsets, state_transfer=state_transfer)
    if units:
        units.stream = units.shared
    mark('planning')
    pages = native_graph_emit.fixed_pages(graphs, blocks, offsets) if graphs and offsets is not None else []
    if arm_runtime:
        pages = native_graph_emit.ordinary_pages(pages, graphs, blocks, offsets or {})
    if combined:
        # Keep the main image's grant priority and share only unused capacity.
        for page in pages:
            if len(units.pages) < 8 and page not in units.pages:
                units.pages.append(page)
        yield '#include "../shared.hpp"'
    else:
        yield from page_plan(pages, 'inline' if units else 'static')
    mark('executable')
    # Compile bridges with the ordinary guard, precise refusal and charge.
    # Keep them out of every original table, shortcut and direct edge. Only
    # separately validated native owners may resolve a miss to a bridge.
    for pc, seq in chain(blocks.items(), bridges):
        if pc in compact:
            continue
        if units:
            units.function()
        last = seq[-1][0]
        end = last.address + last.size
        split = pc in split_blocks and not units
        resume = 'Resume' if split else 'false'
        retry = set()
        guards, operands = bind(seq, resume, data=data_offsets, retry=retry)
        ordinary = f'ordinary{pc}' if pc in regions or pc in graph_roots else f'b{pc}'
        # Machine::r is fixed for the dispatch. Snapshot only the host
        # pointer, never the guest registers. A guest store or helper call
        # cannot rebind it. Guest memory operands remain free to alias.
        bank = '  [[maybe_unused]] auto* const regs = m.r;'
        if split:
            yield f'{linkage}PS5_ARM_BLOCK void r{pc}(Machine&);'
            yield 'template<bool Resume>'
            yield f'static inline __attribute__((always_inline)) PS5_ARM_BLOCK void code{pc}(Machine& m) {{'
            yield bank
            yield '  auto budget = m.left;'
            for name, _ in guards.values():
                yield f'  uint8_t* {name} = nullptr;'
            yield '  if constexpr (Resume) {'
            yield '    switch (m.pc) {'
            for j, (i, *_) in enumerate(seq):
                address = i.address
                yield f'    case {literal(address)}:'
                yield f'      if (!m.enter({literal(address)}, {end-address}, 1)) return;'
                yield f'      budget += {j};'
                yield f'      goto at_{address};'
            yield '    default: return;'
            yield '    }'
            yield '  }'
        else:
            yield f'{linkage}PS5_ARM_BLOCK void {ordinary}(Machine& m) {{'
            yield bank
            yield '  const auto budget = m.left;'
            for name, _ in guards.values():
                yield f'  uint8_t* {name} = nullptr;'
        fast = native_frame.trace(seq, blocks, shortcuts, call_events=call_events, dispatch_stats=dispatch_stats, data_offsets=data_offsets)
        if fast and split:
            yield '  if constexpr (!Resume) {'
        yield from fast
        if fast and split:
            yield '  }'
        yield f'  if (!m.enter({literal(pc)}, {end-pc}, {len(seq)})) {{'
        if pc in split_blocks:
            # A short budget and an interior entry use the same guarded path.
            target = shared_resume or f'r{pc}'
            yield f'    if (budget && budget < {len(seq)}) {{ [[clang::musttail]] return {target}(m); }}'
        yield '    return;'
        yield '  }'
        # Only a full block entry executes the entire preceding prefix.
        # Interior and short-budget resumes must publish both banks.
        scalar = 0
        for j, (i, body, edges, cc) in enumerate(seq):
            if split:
                yield f'at_{i.address}:'
                if j:
                    yield f'  if constexpr (Resume) if (budget == {j}) return m.commit({literal(i.address)}, 0);'
            yield '  {'
            exit_at = f'return m.refuse({literal(i.address)}, budget - {j});'
            if j in guards:
                name, probe = guards[j]
                yield f'    if constexpr (!{resume}) {{'
                yield f'      {name} = {probe};'
                # A wider probe must fall back to each original access even
                # on a finite dispatch with runtime data offsets disabled.
                if j not in retry:
                    refuse = ' && !m.data_offsets' if probe.startswith('m.affine_ram<') else ''
                    yield f'      if (!{name}{refuse}) {exit_at}'
                yield '    }'
            # Fixed pages are required for split workers and exclude memory stats.
            if not units and data_offsets and (j not in operands or split):
                yield from native_region.inventory_marker(i, resume_only=j in operands)
            options = shortcuts.get(i.address)
            if options:
                slot = operands.get(j, 'regs[4]')
                for line in verified_ret(slot, options, exit_at, f'budget - {j+1}', dispatch_stats):
                    yield '    '+line
                yield '  }'
                continue
            if j in operands:
                body, _, _ = lower(i, operands[j])
            elif arm_runtime and (fixed := native_graph_emit.fixed_read(i)) is not None and (fixed & ~4095) in pages:
                body, _, _ = lower(i, f'm.fixed_read<{literal(fixed)}, true>()')
            if graph_scalar.vector_instruction(i):
                access = graph_scalar.move(i, body)
                if access is None:
                    scalar = 0
                elif access.load:
                    bit = 1 << access.reg
                    if scalar & bit:
                        body = [f'if (!m.load_vec<{access.width}, {resume}>({access.address}, {access.reg})) return;']
                    scalar |= bit
            for line in body:
                # Materialize PC and remaining budget only at an edge or a
                # guard failure. A resume path includes only its own prefix.
                yield '    '+line.replace('m.r[', 'regs[').replace('return;', exit_at)
            if call_events and i.mnemonic == 'call':
                yield '    ' + native_region.call_event(edges)
            if not edges:  # RET, indirect JMP or indirect CALL.
                yield f'    m.commit(target, budget - {j+1});'
                if dispatch_stats:
                    yield '    m.transfer(false);'
                if compiled_services and (call := native_region.service_call(i)):
                    if arm_runtime:
                        call = 'if (m.owned) ' + call
                    yield '    '+call
                yield '    return;'
            elif cc is not None:
                yield f'    if (m.cond({cc})) {{ m.commit({literal(edges[0])}, budget - {j+1}); {go(edges[0])} }}'
                yield f'    m.commit({literal(edges[1])}, budget - {j+1}); {go(edges[1])}'
            elif i is last:
                if i.mnemonic == 'call' and len(edges) == 2 and edges[1] in predicted:
                    yield f'    m.predict(regs[4], {literal(edges[1])}, b{edges[1]});'
                yield f'    m.commit({literal(edges[0])}, budget - {j+1});'
                yield '    '+go(edges[0])
            yield '  }'
        yield '}'
        if split:
            yield f'{linkage}PS5_ARM_BLOCK void {ordinary}(Machine& m) {{ [[clang::musttail]] return code{pc}<false>(m); }}'
            yield f'{linkage}PS5_ARM_BLOCK void r{pc}(Machine& m) {{ [[clang::musttail]] return code{pc}<true>(m); }}'
    mark('data')
    if units:
        units.stream = units.owner
    if not linked:
        yield 'static constexpr Entry entries[] = {'
        for pc, target in entrypoints.items():
            yield f'  {{{literal(pc)}, {target}}},'
        yield '};'
    if units and (split_blocks or compact):
        from arm_resume import Resumes
        resumes = Resumes(blocks, shortcuts, pages, predicted, dispatch_stats, lower, verified_ret,
                          compact=compact)
        if linked:
            # Keep the initializer out of the handlers' unit. Otherwise LLVM
            # walks every target for each step that indexes the table.
            units.stream = units.parts[0]
            yield from resumes.heads(shared_resume, linked=True)
        # Every image has at least two ordinary units. Separate the step
        # pointers from advance() so LLVM cannot expand the dispatch cycle.
        step_unit = units.parts[1] if linked else None
        units.stream = units.image('resumes.hpp')
        units.parts.insert(0, units.stream)
        yield from resumes.emit(shared_resume, directory=units.table_directory, step_unit=step_unit, mark=mark)
        units.stream = units.owner
    if bridges:
        yield '#define PS5_ARM_PAGE_BRIDGES 1'
        for pc, seq in bridges:
            data = b''.join(i.bytes for i, *_ in seq)
            yield f'static constexpr uint8_t bridge_{pc}[] = {{' + ','.join(map(str, data)) + '};'
        yield 'static constexpr Span bridge_spans[] = {'
        for pc, _ in bridges:
            yield f'  {{{literal(pc)}, bridge_{pc}}},'
        yield '};'
        yield 'static constexpr Entry bridge_entries[] = {'
        for pc, _ in bridges:
            yield f'  {{{literal(pc)}, b{pc}}},'
        yield '};'


def main(*, seeds=(), providers=(), units=None, timings=None):
    def mark(stage):
        if timings and (clock := timings.get('_clock')):
            clock.mark(stage)

    mark('discovery')
    cli = argparse.ArgumentParser(description=__doc__)
    source = cli.add_mutually_exclusive_group(required=True)
    source.add_argument('--profile', type=Path)
    source.add_argument('--raw', type=Path)
    source.add_argument('--static', type=Path, metavar='RX',
                        help='build an owner from a file-backed RX image without a profile')
    cli.add_argument('--entry', type=lambda x: int(x, 0), help='static guest entry address')
    cli.add_argument('--static-graph-policy', choices=('pruned', 'structural'),
                     help='compare offline static graph plans (default: baseline connectivity)')
    cli.add_argument('--base', type=lambda x: int(x, 0))
    cli.add_argument('--blocks', type=int, help='profile or raw row limit (default 1000)')
    cli.add_argument('--arm-runtime', action='store_true',
                     help='build native-owner graphs with frame/data proofs, state transfer, '
                          'compiled services and verified page bridges (default with graph trace and startup text)')
    cli.add_argument('--compiled-services', action='store_true',
                     help='emit guarded service calls at indirect PLT exits (requires the ARM runtime preset)')
    cli.add_argument('--call-events', action='store_true', help='audit committed guest calls on a trained graph owner')
    cli.add_argument('--dispatch-stats', action='store_true',
                     help='instrument internal guest transfers for PS5_ARM_DISPATCH_STATS')
    cli.add_argument('--warm-sites', type=Path,
                     help='optional full n0-sites.tsv for private fallback precompilation')
    cli.add_argument('--warm-fallback-only', action='store_true',
                     help='omit exact generated entries from the final --warm-sites list')
    cli.add_argument('--include-startup', action='store_true',
                     help='append verified N0 shapes after the selected gameplay rows')
    cli.add_argument('--startup-text', nargs=2, metavar=('BASE', 'FILE'),
                     help='supply raw RX text for bounded continuations and limit combined code to this image')
    cli.add_argument('--page-bridges', action='store_true',
                     help='compile verified straight-line gaps across RX pages for admitted native owners')
    cli.add_argument('--fallback-log', type=Path,
                     help='extend combined code from checked misses in a private CPU log')
    cli.add_argument('--output', type=Path, required=True)
    trace = cli.add_mutually_exclusive_group()
    trace.add_argument('--graph-trace', type=Path, help='select connected graphs from a private block-entry trace')
    cli.add_argument('--graph-state-transfer', action='store_true',
                     help='carry live registers and flags across selected graph edges (requires --graph-offsets)')
    cli.add_argument('--graph-data-offsets', action='store_true',
                     help='prove spans for stable base + displacement operands (requires --graph-offsets)')
    cli.add_argument('--graph-frame-offsets', action='store_true',
                     help='experimentally carry checked RBP ranges (requires --graph-offsets)')
    cli.add_argument('--graph-lazy-flags', action='store_true',
                     help='defer integer flags across graph edges to a full overwrite')
    cli.add_argument('--graph-flag-flow', action='store_true',
                     help='experimentally defer flags within and across verified graph paths')
    cli.add_argument('--graph-edge-accounting', action='store_true',
                     help='use static graph distances for instruction and block accounting')
    cli.add_argument('--graph-prefix-study', type=int, metavar='N',
                     help='estimate prefix coverage for 1 to 512 block copies without changing emitted code')
    cli.add_argument('--graph-prefix-replay', type=Path, action='append', default=[], metavar='TRACE',
                     help='replay a fixed prefix plan on an additional trace, in argument order')
    proofs = cli.add_mutually_exclusive_group()
    proofs.add_argument('--graph-offsets', action='store_true',
                        help='share checked stack ranges along compatible graph edges')
    proofs.add_argument('--graph-stack-ranges', action='store_true',
                        help='try shared stack ranges across a graph (requires --graph-trace)')
    trace.add_argument('--region-trace', type=Path, help='private little-endian block-entry trace')
    cli.add_argument('--regions', type=int, default=64, help='maximum experimental regions (default 64)')
    args = cli.parse_args()
    if units and not args.static:
        cli.error('parallel emission requires --static')
    if args.static:
        if args.base is None or args.entry is None:
            cli.error('--static requires --base and --entry')
        if (args.graph_trace or args.region_trace or args.warm_sites or args.startup_text
                or args.fallback_log or args.graph_prefix_study is not None or args.graph_prefix_replay
                or args.include_startup or args.page_bridges or args.blocks is not None):
            cli.error('--static cannot consume profile, trace, startup or ranked block inputs')
        args.arm_runtime = True
    elif args.entry is not None:
        cli.error('--entry requires --static')
    elif args.static_graph_policy:
        cli.error('--static-graph-policy requires --static')
    if args.call_events and (args.static or not args.graph_trace or not args.startup_text or args.graph_stack_ranges):
        cli.error('--call-events requires a trained graph owner')
    if args.blocks is None:
        args.blocks = 1000
    if args.graph_trace and args.startup_text and not args.graph_stack_ranges:
        args.arm_runtime = True
    if args.arm_runtime:
        if not args.static and (not args.graph_trace or not args.startup_text):
            cli.error('--arm-runtime requires --graph-trace and --startup-text')
        if args.graph_stack_ranges:
            cli.error('--arm-runtime uses graph offsets, not --graph-stack-ranges')
        args.graph_offsets = args.compiled_services = True
        args.page_bridges = not args.static
        args.graph_frame_offsets = args.graph_data_offsets = args.graph_state_transfer = True
    if args.fallback_log and not args.arm_runtime:
        cli.error('--fallback-log requires combined generation')
    if args.warm_fallback_only and not args.warm_sites:
        cli.error('--warm-fallback-only requires --warm-sites')
    if args.include_startup and not (args.profile and args.warm_sites):
        cli.error('--include-startup requires --profile and --warm-sites')
    if args.startup_text and not args.include_startup:
        cli.error('--startup-text requires --include-startup')
    if args.page_bridges and not args.startup_text:
        cli.error('--page-bridges requires --startup-text')
    has_graph = args.graph_trace or args.static
    if args.graph_lazy_flags and not has_graph:
        cli.error('--graph-lazy-flags requires --graph-trace')
    if args.graph_flag_flow and not has_graph:
        cli.error('--graph-flag-flow requires --graph-trace')
    if args.graph_edge_accounting and not has_graph:
        cli.error('--graph-edge-accounting requires --graph-trace')
    if args.graph_state_transfer and not args.graph_offsets:
        cli.error('--graph-state-transfer requires --graph-offsets')
    if args.graph_data_offsets and not args.graph_offsets:
        cli.error('--graph-data-offsets requires --graph-offsets')
    if args.graph_frame_offsets and not args.graph_offsets:
        cli.error('--graph-frame-offsets requires --graph-offsets')
    if args.graph_offsets and not has_graph:
        cli.error('--graph-offsets requires --graph-trace')
    if args.graph_stack_ranges and not args.graph_trace:
        cli.error('--graph-stack-ranges requires --graph-trace')
    if args.graph_prefix_study is not None:
        if not args.graph_offsets or not 1 <= args.graph_prefix_study <= 512:
            cli.error('--graph-prefix-study requires --graph-offsets and a limit from 1 to 512')
    elif args.graph_prefix_replay:
        cli.error('--graph-prefix-replay requires --graph-prefix-study')
    if args.blocks < 1 or bool(args.raw or args.static) != (args.base is not None):
        cli.error('positive block count required, --base is for raw or static input only')
    text = instructions = None
    if args.static:
        import arm_static
        import native_warm
        text = native_warm.StartupText(str(args.base), args.static)
        stats = {}
        if timings is not None:
            start = time.monotonic_ns()
        instructions = {}
        rows = arm_static.discover(text.data, text.base, args.entry, stats=stats,
                                   seeds=seeds, providers=providers, instructions=instructions)
        if timings is not None:
            timings['discovery_ms'] = (time.monotonic_ns() - start) / 1e6
        mark('planning')
        if units and units.entries is not None:
            units.entries.collect_callbacks(text.base, text.data, rows)
    elif args.raw:
        rows = [dict(pc=args.base, hex=args.raw.read_bytes().hex(), retired=1)]
    else:
        with (args.profile/'blocks.jsonl').open() as f:
            rows = [json.loads(line) for line in f]
    warm = None
    startup = [] if args.include_startup else None
    if args.warm_sites:
        if not args.profile:
            cli.error('--warm-sites requires --profile')
        import native_warm
        if args.startup_text:
            text = native_warm.StartupText(*args.startup_text)
        warm = native_warm.hints(args.warm_sites, rows, startup=startup, text=text)
    if args.arm_runtime and not args.static:
        # Validate the entire N0 inventory above, including unselected rows.
        # Session-generated services can differ between launchers. They are
        # checked exits, never part of this file-backed image or its hints.
        def owned(row):
            return text.match(row['pc'], bytes.fromhex(row['hex']))

        ranked = ranked_rows(rows, args.blocks)
        rows = list(filter(owned, ranked))
        startup = list(filter(owned, startup))
        warm = [pc for pc in warm if text.base <= pc < text.base + len(text.data)]
        print('outside image in ranked cut', len(ranked) - len(rows))
    # A library may be entirely checked. Keep its immutable descriptor even
    # when it contributes no native spans or entries. The main stays strict.
    library = units is not None and units.library and units.pages is not None
    image = text if args.arm_runtime else None
    blocks, spans, observed = inventory(rows, args.blocks, allow_empty=library or bool(startup),
                                        image=image, stats=stats if args.static else None,
                                        instructions=instructions)
    del instructions
    if args.static:
        print('ARM_STATIC', json.dumps(stats, sort_keys=True))
    if startup is not None:
        print('additional startup shapes', len(startup))
    if startup:
        # Filling gaps can join old blocks or move their 64-instruction
        # cuts. Preserve all prior public starts and interior resume PCs.
        retained = set(blocks)
        for seq in blocks.values():
            if any(i.address in observed for i, *_ in seq[1:]):
                retained.update(i.address for i, *_ in seq[1:])
        del blocks, spans
        selected = ranked_rows(rows, args.blocks) + startup
        blocks, spans, observed = inventory(selected, len(selected), image=image)
        observed.update(retained)
    bridges, bridge_spans = (), []
    if args.page_bridges:
        gaps = text.page_bridges(blocks, lower)
        if not gaps and not args.arm_runtime:
            cli.error('no verified page bridges')
        extra, bridge_spans, _ = inventory(gaps, len(gaps), allow_empty=args.arm_runtime, image=text)
        if len(extra) != len(gaps) or any(len(extra.get(r['pc'], ())) != r['insns'] for r in gaps):
            raise ValueError('invalid page bridges')
        bridges = sorted(extra.items())
        print('page bridges', len(bridges))
    # Profile-specific gaps have no publication evidence in a static input.
    added = text.fallthroughs(blocks, lower) if text and not args.static else []
    if text and not added and not bridges and not args.arm_runtime:
        cli.error('no verified startup fallthroughs')
    if added:
        print('static fallthrough instructions', len(added))
        # New isolated spans cannot move any existing block cut. Give every
        # instruction its own observed entry for cold resumes and short budgets.
        extra, ranges, starts = inventory(added, len(added), image=text)
        if blocks.keys() & starts:
            raise ValueError('overlapping startup entry')
        blocks.update(extra)
        spans = sorted(spans + ranges)
        observed.update(starts)
    if args.fallback_log:
        paths, resumes = native_warm.fallback_paths(
            args.fallback_log, text, blocks, spans + list(bridge_spans), lower)
        extra, ranges, starts = inventory(paths, len(paths), allow_empty=True, image=text)
        blocks.update(extra)
        spans = sorted(spans + ranges)
        observed.update(starts | resumes)
        print('fallback instructions', len(paths), 'existing resumes', len(resumes))
    if text:
        checked = sorted(spans + bridge_spans) if bridges else spans
        if any(a + len(data) > b for (a, data), (b, _) in zip(checked, checked[1:])):
            raise ValueError('overlapping startup span')
        if args.arm_runtime and not all(text.match(pc, data) for pc, data in checked):
            raise ValueError('native span outside startup text')
    # The image inventory is final. Selection and emission share even an empty map.
    shortcuts = continuations(blocks)
    regions = {}
    graphs = []
    weights = {} if args.graph_offsets else None
    if has_graph:
        import native_graph
        if args.static:
            graphs = native_graph.select_static(blocks, spans, shortcuts, args.entry,
                                                policy=args.static_graph_policy or 'baseline')
            if not graphs and not library:
                cli.error('no reachable native graph in static image')
        else:
            words = native_region.trace_words(args.graph_trace)
            graphs = native_graph.select(blocks, spans, words, shortcuts, weights=weights)
        print('experimental graphs', len(graphs), 'blocks', sum(len(g.nodes) for g in graphs))
        if args.arm_runtime:
            import graph_offsets
            print('ARM_GRAPH_OBJECTS', json.dumps(graph_offsets.object_inventory(graphs, blocks, fuse)))
        if args.graph_prefix_study is not None:
            import graph_prefix
            paths = graph_prefix.select(graphs, words, args.graph_prefix_study)
            study = dict(limit=args.graph_prefix_study, copies=len(paths),
                         training=graph_prefix.replay(graphs, words, paths))
            # Additional traces may score the frozen plan but cannot select edges.
            study['replays'] = [graph_prefix.replay(graphs, native_region.trace_words(p), paths)
                                for p in args.graph_prefix_replay]
        if args.graph_trace:
            del words
    if args.region_trace:
        if not 1 <= args.regions <= 512:
            cli.error('--regions must be between 1 and 512')
        eligible = {pc:seq for pc, seq in blocks.items() if not native_frame.trace(seq, blocks, shortcuts)}
        regions = native_region.select(eligible, native_region.trace_words(args.region_trace), args.regions)
        print('experimental regions', len(regions), 'cloned instructions',
              sum(len(blocks[pc]) for path in regions.values() for pc in path))
    os.umask(0o077)
    with args.output.open('x') as f:
        if units:
            units.start(f, blocks, graphs)
        for line in emit(blocks, spans, observed, regions, graphs, shortcuts=shortcuts,
                         compiled_services=args.compiled_services,
                         dispatch_stats=args.dispatch_stats, stack=args.graph_stack_ranges, call_events=args.call_events,
                         offsets=weights, warm=warm, warm_fallback_only=args.warm_fallback_only,
                         lazy_flags=args.graph_lazy_flags, edge_accounting=args.graph_edge_accounting,
                         flag_flow=args.graph_flag_flow, frame_offsets=args.graph_frame_offsets,
                         data_offsets=args.graph_data_offsets, state_transfer=args.graph_state_transfer,
                         bridges=bridges, arm_runtime=args.arm_runtime, units=units,
                         resume_all=bool(args.static), mark=mark,
                         image=(text.base, text.data) if text else None):
            (units.stream if units else f).write(line + '\n')
    print('native blocks', len(blocks), 'instruction sites', sum(map(len, blocks.values())),
          'immutable spans', len(spans))
    if args.graph_prefix_study is not None:
        print('ARM_GRAPH_PREFIX', json.dumps(study, sort_keys=True))


if __name__ == '__main__':
    main()
