"""Offline, profile-guided block regions for the experimental ARM dispatcher.

A successful block entry does not prove its retirement, any branch, a
memory grant or a return address. The trace only ranks codegen candidates.
"""
from array import array
from collections import Counter
import re
import sys
import native_atomic
import native_masked
import native_strings
import native_x87
from fex_regions_aot import LIMIT, REG, RETURNS, literal, X86_OP_MEM, X86_OP_REG, X86_OP_IMM


def address_only(op):
    # An encoded address alone does not imply that guest RAM is touched.
    return op in ('lea', 'nop') or op.startswith('prefetch')


def fixed_access(op):
    # Hints never require RAM. Masked and repeated operands can be
    # inactive, so their helpers must decide whether to access memory.
    return (not address_only(op)
            and op not in native_atomic.BIT_STRINGS and op not in ('clflush', 'clwb')
            and op not in native_x87.OPS and op not in native_masked.MASKED and op not in native_strings.REPEATED)


def inventory_marker(i, graph=0, resume_only=False):
    if address_only(i.mnemonic):
        return
    src = next((a for a in i.operands if a.type == X86_OP_MEM), None)
    stack = i.mnemonic in ('call', 'push', 'pop') or i.mnemonic in RETURNS
    if src is None:
        if not stack:
            return
        kind = 'stack'
    else:
        mem = src.mem
        base = i.reg_name(mem.base)
        dst = i.operands[0]
        if mem.index:
            kind = 'indexed'
        elif not mem.base or base == 'rip':
            kind = 'fixed'
        elif base in ('rsp', 'rbp'):
            kind = 'stack'
        elif (i.mnemonic in ('mov', 'movzx', 'movsx', 'movsxd') and
              dst.type == X86_OP_REG and REG.get(i.reg_name(dst.reg)) == REG[base]):
            kind = 'replacing'
        else:
            kind = 'first'
    # CALL/PUSH [memory] performs an independent second access to the stack.
    second = ', true' if stack and src is not None else ''
    condition = 'if constexpr (Resume) ' if resume_only else ''
    yield '#ifdef PS5_ARM_MEMORY_STATS'
    yield f'    {condition}m.inventory(Machine::Kind::{kind}, {literal(i.address)}, {graph}{second});'
    yield '#endif'


def trace_words(path):
    size = path.stat().st_size
    if not size or size % 8 or size > (128 << 20):
        raise ValueError('expected at most 128 MiB of complete little-endian uint64 entries')
    result = array('Q')
    with path.open('rb') as f:
        result.fromfile(f, size//8)
    if sys.byteorder != 'little':
        result.byteswap()
    return result


def compatible(blocks, path):
    # No interior entries. Unknown dynamic targets are compared against
    # the real operand in generated code, never authorized by frequency.
    if not all(pc in blocks and 0 < pc < LIMIT for pc in path):
        return False
    for pc, target in zip(path, path[1:]):
        i, _, edges, cc = blocks[pc][-1]
        if edges and target not in (edges if cc is not None else edges[:1]):
            return False
    return True


def select(blocks, words, limit, confidence=0.8, max_steps=128):
    visits = Counter(words)
    paths = {}
    # Fixed-width slices avoid constructing millions of Python tuples.
    # The byte representation is host order only within this function.
    raw = words.tobytes()
    for width in (16, 12, 8, 4):
        size = width*8
        hits = Counter(raw[j:j+size] for j in range(0, len(raw)-size+1, 8))
        for key, weight in hits.items():
            if weight < 2:
                continue
            path = tuple(array('Q', key))
            start = path[0]
            if start in paths or weight < visits[start]*confidence or not compatible(blocks, path):
                continue
            steps = sum(len(blocks[pc]) for pc in path)
            if steps <= max_steps:
                paths[start] = weight, path
    ranked = sorted(paths.values(), key=lambda item: (-item[0]*(len(item[1])-1), item[1]))
    return {path[0]:path for _, path in ranked[:limit]}


# Scalar instructions expose their GPR operands directly in the existing
# lowering. Vector helpers use the resident banks. Scalar conversions write one GPR
# by reference, and compare reads/writes the arithmetic flags.
GPR = re.compile(r'(?:m\.r|regs)\[(\d+)\]')
WRITE = re.compile(r'm\.r\[(\d+)\]\s*(?:[+-]=|=(?!=))')
FLAGS = 1 << 16


def local(line):
    return (line.replace('m.r[', 'regs[').replace('m.flags', 'flags')
            .replace('m.add(', 'integer::add(flags, ')
            .replace('m.logic(', 'integer::logic(flags, ')
            .replace('m.cond(', 'integer::cond(flags, '))


def modified(insn, body):
    text = '\n'.join(body)
    bits = 0
    for j in WRITE.findall(text):
        bits |= 1 << int(j)
    if insn.mnemonic in ('fucomi', 'fucompi'):
        bits |= FLAGS
    if insn.mnemonic == 'fnstsw' and insn.operands[0].type == X86_OP_REG:
        bits |= 1  # AX
    if 'fp::truncate' in text or 'fp::round_ss(' in text:
        bits |= 1 << REG[insn.reg_name(insn.operands[0].reg)]
    if any(x in text for x in ('m.add(', 'm.logic(', 'm.flags =', 'm.flags |=', 'fp::compare(')):
        bits |= FLAGS
    return bits


def stack_delta(i):
    """Known implicit adjustment for lowered 64-bit stack instructions."""
    if i.mnemonic in ('push', 'call'):
        return -8
    if i.mnemonic in RETURNS or (i.mnemonic == 'pop' and i.reg_name(i.operands[0].reg) != 'rsp'):
        return 8
    # POP RSP replaces the stack base with an arbitrary value.
    return None


def grants(path, blocks):
    """Prove fixed stack slots from the entry RSP/RBP. Only SP changes
    with an unambiguous delta survive a write to the corresponding base.
    Each grant is one bounded, checked, read/write host allocation.
    """
    known = {4: 0, 5: 0}
    accesses = {4: [], 5: []}
    for k, pc in enumerate(path):
        for j, (i, body, _, _) in enumerate(blocks[pc]):
            op, args = i.mnemonic, i.operands
            mem = [a for a in args if a.type == X86_OP_MEM]
            base = None
            delta = stack_delta(i)
            if delta is not None:
                if not mem:
                    base, disp, size = 4, min(0, delta), 8
            elif op in ('add', 'sub') and args[0].type == X86_OP_REG and (
                    i.reg_name(args[0].reg) == 'rsp' and args[1].type == X86_OP_IMM):
                delta = args[1].imm * (1 if op == 'add' else -1)
            elif len(mem) == 1 and fixed_access(op):
                x = mem[0].mem
                if x.base and not x.index and not x.segment and i.addr_size == 8:
                    base = REG.get(i.reg_name(x.base))
                    disp, size = x.disp, mem[0].size
            if base in known:
                accesses[base].append(((k, j), known[base]+disp, size))
            writes = modified(i, body)
            for reg in list(known):
                if writes & (1 << reg):
                    if reg == 4 and delta is not None:
                        known[reg] += delta
                    else:
                        del known[reg]
    probes, slots = [], {}
    for reg, uses in accesses.items():
        if len(uses) < 2:
            continue
        lo = min(d for _, d, _ in uses)
        width = max(d+w for _, d, w in uses) - lo
        if width > 1024:
            continue
        name = f'proof{reg}'
        probes.append((name, f'm.stack_ram<true, {int(reg==5)}>(m.r[{reg}] + {literal(lo)}, {width})'))
        for key, d, w in uses:
            slots[key] = f'm.operand<false>(entry{reg} + {literal(d)}, {name}, {d-lo}, {w}, true)'
    return probes, slots


def call_event(edges):
    # Only after operand validation and the return-address push succeeded.
    if edges:
        return f'call_audit::entered({literal(edges[0])}, false);'
    return 'call_audit::entered(target, true);'


def service_call(i):
    """Only a canonical PLT JMP supplies a fixed slot, never a binding."""
    if i.mnemonic == 'jmp' and i.size == 6 and i.bytes[:2] == b'\xff\x25':
        slot = i.address + i.size + i.disp
        if 0 < slot <= LIMIT - 8:
            return f'm.try_service({literal(i.address)}, {literal(slot)});'


def indirect_exit(i, commit, compiled_services, dispatch_stats):
    # Publish all live state and retire the JMP before admission. Neither
    # a guard miss nor an accepted service can reuse this path's grants.
    if dispatch_stats:
        commit += ' m.transfer(false);'
    if compiled_services and (call := service_call(i)):
        return f'{{ {commit} {call} return; }}'
    return f'{{ {commit} return; }}' if dispatch_stats else 'return ' + commit


def block_name(pc):
    return f'b{pc}'


def tail(target, dispatch_stats):
    """Only guest edges count. Wrapper, guard and resume calls are plumbing."""
    if target is None:
        return 'm.transfer(false); return;' if dispatch_stats else 'return;'
    event = 'm.transfer(true); ' if dispatch_stats else ''
    return f'{event}[[clang::musttail]] return {target}(m);'


def emit(path, blocks, bind, lower, fuse, *, compiled_services=False, dispatch_stats=False):
    """Generate a straight-line fast path and a state map per side exit.

    The entry wrapper proves a sufficient budget for the entire path.
    Each successful entry remains individually cancellable. No profile
    observation replaces an instruction guard or authorizes a memory read.
    """
    if not compatible(blocks, path):
        raise ValueError('invalid region edge')
    probes, slots = grants(path, blocks)
    steps = dirty = 0
    lines = []
    put = lines.append

    def save(target, count, refused=False):
        return f'publish({target}, {steps}, {count}, {dirty}, {int(refused)});'

    for index, pc in enumerate(path):
        seq = blocks[pc]
        last = seq[-1][0]
        guards, operands = bind(seq, 'false')
        # Do not split a fused proof across separately checked ranges.
        for group in fuse(seq):
            uses = [j for j, *_ in group['uses']]
            if all((index, j) in slots for j in uses):
                guards.pop(uses[0])
        for j in range(len(seq)):
            if (index, j) in slots:
                operands[j] = slots[index, j]
        addr = literal(pc)
        if index and dispatch_stats:
            put('if (m.links) ++m.links->local;')
        put(f'if (std::atomic_ref(cancel).load(std::memory_order_relaxed)) return {save(addr, index)}')
        put(f'm.record_entry({addr});')
        put('{')
        for j, (i, body, edges, cc) in enumerate(seq):
            refusal = 'return '+save(literal(i.address), index+1, True)
            if j in guards:
                name, probe = guards[j]
                put(f'  auto* const {name} = {probe};')
                put(f'  if (!{name}) {refusal}')
            if j in operands:
                body, _, _ = lower(i, operands[j])
            put('  {')
            for line in body:
                if 'fp::compare(' in line:
                    put('    m.flags = flags;')
                if i.mnemonic in RETURNS and index+1 < len(path):
                    expected = literal(path[index+1])
                    line = line.replace('!m.memory.text(target)', f'(target != {expected} && !m.memory.text(target))')
                put('    '+local(line).replace('return;', refusal))
                if 'fp::compare(' in line:
                    put('    flags = m.flags;')
            dirty |= modified(i, body)
            steps += 1
            if i is last:
                nxt = path[index+1] if index+1 < len(path) else None
                if not edges:
                    # RET/indirect control has actually loaded and validated
                    # its target. On a mismatch exit with the observed target.
                    check = f'if (target != {literal(nxt)}) ' if nxt else ''
                    leave = indirect_exit(i, save("target", index+1), compiled_services, dispatch_stats)
                    put(f'    {check}{leave}')
                else:
                    target = nxt or edges[0]
                    if cc is not None:
                        cold = int(target == edges[0])
                        commit = save(literal(edges[cold]), index+1)
                        leave = f'{{ {commit} m.transfer(false); return; }}' if dispatch_stats else 'return ' + commit
                        put(f'    if (integer::cond(flags, {cc ^ cold})) {leave}')
                    if not nxt:
                        put('    '+save(literal(target), index+1))
                        put('    ' + tail(f'b{target}' if target in blocks else None, dispatch_stats))
            put('  }')
        put('}')
    used = sorted(set(map(int, GPR.findall('\n'.join(lines)))))
    if any(j >= 16 for j in used) or any(dirty & (1 << j) and j not in used for j in range(16)):
        raise ValueError('invalid region register')
    entry = path[0]
    yield f'static PS5_ARM_BLOCK void ordinary{entry}(Machine&);'
    yield f'static PS5_ARM_BLOCK void b{entry}(Machine& m) {{'
    yield '  const auto budget = m.left, stop = m.stop, service = m.service;'
    fallback = f'{{ [[clang::musttail]] return ordinary{entry}(m); }}'
    yield f'  if (budget < {steps}) {fallback}'
    for pc in dict.fromkeys(path):
        last = blocks[pc][-1][0]
        size = last.address + last.size - pc
        yield f'  if (stop - {literal(pc)} < {size} || service - {literal(pc)} < {size}) {fallback}'
    for name, expr in probes:
        yield f'  const auto entry{name[-1]} = m.r[{name[-1]}];'
        yield f'  auto* const {name} = {expr};'
        yield f'  if (!{name}) {fallback}'
    yield '  auto& cancel = m.cancel;'
    yield '  [[maybe_unused]] uint64_t regs[16];'
    for j in used:
        yield f'  regs[{j}] = m.r[{j}];'
    yield '  [[maybe_unused]] uint32_t flags = m.flags;'
    yield '  auto publish = [&](uint64_t pc, unsigned steps, unsigned blocks, [[maybe_unused]] unsigned dirty, bool fault) __attribute__((always_inline)) {'
    for j in used:
        if dirty & (1 << j):
            yield f'    if (dirty & {1 << j}) m.r[{j}] = regs[{j}];'
    if dirty & FLAGS:
        yield f'    if (dirty & {FLAGS}) m.flags = flags;'
    yield '    if (m.links && blocks) {'
    yield '      ++m.links->regions;'
    yield '      m.links->region_blocks += blocks;'
    yield '      m.links->region_charges += steps;'
    yield '    }'
    yield '    m.blocks += blocks;'
    yield '    if (fault) m.refuse(pc, budget - steps);'
    yield '    else m.commit(pc, budget - steps);'
    yield '  };'
    for line in lines:
        if 'integer::' in line:
            line = '[[clang::always_inline]] '+line
        yield '  '+line
    yield '}'
