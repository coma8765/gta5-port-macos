"""Emit private, statically linked x86 integer regions for the checked FEX experiment.

Run with Python 3.10+ and Capstone 5. Never publish the generated header.
"""
import argparse
from collections import deque
import csv
import json
from pathlib import Path

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from capstone.x86_const import X86_OP_REG, X86_OP_MEM, X86_OP_IMM

decoder = Cs(CS_ARCH_X86, CS_MODE_64)
decoder.detail = True
LIMIT = 1 << 47
MAX_TEXT_BYTES = 256 << 20


def valid_text_range(base, size):
    return 0 < size <= MAX_TEXT_BYTES and 0 < base <= LIMIT - size


REG = {}
for n, low in enumerate('ax cx dx bx sp bp si di'.split()):
    for name in ('r' + low, 'e' + low, low, (low[0] if n < 4 else low) + 'l'):
        REG[name] = n
for n in range(8, 16):
    for suffix in ('', 'd', 'w', 'b'):
        REG[f'r{n}{suffix}'] = n
COND = 'jo jno jb jae je jne jbe ja js jns jp jnp jl jge jle jg'.split()
RETURNS = ('ret', 'repz ret')
TRANSFERS = ('call', 'jmp', *RETURNS)


class Unsupported(Exception):
    pass


def require(ok):
    if not ok:
        raise Unsupported()


def literal(x):
    return f'0x{x & ((1 << 64) - 1):x}ULL'


def lower(i, operand=None):
    """Return a C++ body, successor PCs and optional x86 condition code."""
    out = []
    emit = out.append
    end = i.address + i.size
    op = i.mnemonic
    args = i.operands
    require(i.addr_size == 8)
    if any(i.prefix) and op not in RETURNS:
        # The padded 64-bit direct CALL still pushes the end of the whole
        # instruction. Do not accept ambiguous 66 E8 or an indirect form.
        require(op == 'call' and i.size == 8 and i.bytes[:4] == b'\x66\x66\x48\xe8'
                and i.imm_size == 4 and len(args) == 1 and args[0].type == X86_OP_IMM
                and args[0].imm == end + int.from_bytes(i.bytes[4:], 'little', signed=True))
    require(all(a.size in (1, 4, 8) for a in args))

    def reg(r):
        name = i.reg_name(r)
        require(name in REG)
        return f'm.r[{REG[name]}]'

    def address(a):
        x = a.mem
        require(not x.segment)
        terms = [literal(x.disp)]
        if x.base:
            terms.append(literal(end) if i.reg_name(x.base) == 'rip' else reg(x.base))
        if x.index:
            terms.append(f'{reg(x.index)} * {x.scale}')
        return operand or ' + '.join(terms)

    def source(a):
        if a.type == X86_OP_IMM:
            return literal(a.imm)
        if a.type == X86_OP_REG:
            return f'({reg(a.reg)} & mask({8*a.size}))'
        require(a.type == X86_OP_MEM)
        emit(f'uint64_t value; if (!m.read<{a.size}>({address(a)}, value)) return;')
        return 'value'

    def assign(a, value):
        require(a.type == X86_OP_REG)
        dst = reg(a.reg)
        high = f'({dst} & ~mask(8)) | ' if a.size == 1 else ''
        emit(f'{dst} = {high}(({value}) & mask({8*a.size}));')

    push_slot = operand or 'm.r[4] - 8'
    pop_slot = operand or 'm.r[4]'

    def push(value):
        emit(f'if (!m.write<8>({push_slot}, {value})) return;')
        emit('m.r[4] -= 8;')

    if op in ('jmp', 'call') or op in COND:
        require(len(args) == 1 and args[0].type == X86_OP_IMM and 0 < args[0].imm < LIMIT)
        target = args[0].imm
        if op == 'call':
            push(literal(end))
        return out, [target] + ([end] if op != 'jmp' else []), COND.index(op) if op in COND else None
    if op in RETURNS:
        # F3 C3 is a near return hint. It consumes one stack word, never RCX.
        require(not args and i.bytes in (b'\xc3', b'\xf3\xc3'))
        emit(f'uint64_t target; if (!m.read<8>({pop_slot}, target) || !target || target >= (1ULL << 47) || !m.memory.text(target)) return;')
        emit('m.r[4] += 8;')
        return out, [], None
    if op in ('push', 'pop'):
        require(len(args) == 1 and args[0].type == X86_OP_REG and args[0].size == 8)
        if op == 'push':
            push(source(args[0]))
        else:
            emit(f'uint64_t value; if (!m.read<8>({pop_slot}, value)) return;')
            # POP RSP overwrites the increment with the value read at old RSP.
            if i.reg_name(args[0].reg) != 'rsp':
                emit('m.r[4] += 8;')
            assign(args[0], 'value')
    elif op == 'nop':
        require(i.size == 1)
    else:
        require(len(args) == 2)
        a, b = args
        if op in ('mov', 'movabs', 'movzx', 'movsx', 'movsxd'):
            v = source(b)
            if op in ('movsx', 'movsxd'):
                v = f'sext({v}, {8*b.size})'
            if a.type == X86_OP_MEM:
                require(op == 'mov' and b.type != X86_OP_MEM)
                emit(f'if (!m.write<{a.size}>({address(a)}, {v})) return;')
            else:
                assign(a, v)
        elif op == 'lea':
            require(b.type == X86_OP_MEM)
            assign(a, address(b))
        elif op in ('add', 'sub', 'cmp', 'test', 'and', 'or', 'xor'):
            # No memory RMW. A guard failure leaves the current instruction untouched.
            require(a.type == X86_OP_REG or op in ('cmp', 'test'))
            require(a.type != X86_OP_MEM or b.type != X86_OP_MEM)
            lhs, rhs = source(a), source(b)
            if op in ('add', 'sub', 'cmp'):
                expr = f'm.add({lhs}, {rhs}, {8*a.size}, {int(op != "add")})'
            else:
                sign = dict(test='&', **{'and': '&', 'or': '|', 'xor': '^'})[op]
                expr = f'm.logic({lhs} {sign} {rhs}, {8*a.size})'
            if op in ('cmp', 'test'):
                emit(f'(void){expr};')
            else:
                assign(a, expr)
        else:
            raise Unsupported()
    return out, [end], None


def region(fetch, root, cap):
    todo = deque([root])
    seen, occupied, code = set(), set(), {}
    while todo and len(code) < cap:
        pc = todo.popleft()
        if pc in seen or not 0 < pc < LIMIT:
            continue
        seen.add(pc)
        i = next(decoder.disasm(fetch(pc), pc, 1), None)
        if not i or pc + i.size >= LIMIT:
            continue
        try:
            body, edges, cc = lower(i)
        except Unsupported:
            continue
        footprint = set(range(pc, pc + i.size))
        if footprint & occupied:
            return {}
        occupied.update(footprint)
        code[pc] = i, body, edges, cc
        todo.extend(edges)
    return code


def useful(code):
    # Profile mode targets linked loops or complete direct call edges.
    has_ret = any(i.mnemonic in RETURNS for i, *_ in code.values())
    for pc, (i, _, edges, _) in code.items():
        if i.mnemonic == 'call' and has_ret and all(e in code for e in edges):
            return True
        if i.mnemonic.startswith('j') and edges[0] <= pc and edges[0] in code:
            return True
    return False


def render(regions):
    yield '// Private generated code and addresses. Do not commit.'
    owners = {}
    for n, code in enumerate(regions):
        spans = []
        continuations = set()
        for pc in sorted(code):
            i, _, edges, _ = code[pc]
            if i.mnemonic == 'call' and all(e in code for e in edges):
                continuations.add(edges[1])
            # A larger graph is more likely to contain a return continuation.
            if pc not in owners or len(code) > len(regions[owners[pc]]):
                owners[pc] = n
            if not spans or pc != spans[-1][0] + len(spans[-1][1]):
                spans.append((pc, bytearray()))
            spans[-1][1].extend(i.bytes)
        for j, (_, data) in enumerate(spans):
            yield f'static constexpr uint8_t bytes_{n}_{j}[] = {{' + ','.join(map(str, data)) + '};'
        yield f'static constexpr Span spans_{n}[] = {{'
        for j, (pc, _) in enumerate(spans):
            yield f'    {{{literal(pc)}, bytes_{n}_{j}}},'
        yield '};'
        yield f'static void run_{n}(Machine& m) {{'
        yield '    switch (m.pc) {'
        for pc in sorted(code):
            yield f'    case {literal(pc)}: goto at_{pc};'
        yield '    default: return;'
        yield '    }'

        def go(target):
            return f'goto at_{target};' if target in code else 'return;'

        for pc in sorted(code):
            i, body, edges, cc = code[pc]
            yield f'at_{pc}: {{'
            yield '    if (!m.ready()) return;'
            for line in body:
                yield '    ' + line
            if i.mnemonic in RETURNS:
                yield '    m.retire(target);'
                for target in sorted(continuations):
                    yield f'    if (m.pc == {literal(target)}) {{ ++m.returns; {go(target)} }}'
                yield '    return;'
            elif cc is not None:
                a, b = edges
                yield f'    if (m.cond({cc})) {{ m.retire({literal(a)}); {go(a)} }}'
                yield f'    m.retire({literal(b)}); {go(b)}'
            else:
                target = edges[0]
                if i.mnemonic == 'call' and target in code:
                    yield '    ++m.calls;'
                yield f'    m.retire({literal(target)}); {go(target)}'
            yield '}'
        yield '}'
    yield 'static constexpr Region regions[] = {'
    for n in range(len(regions)):
        yield f'    {{spans_{n}, run_{n}}},'
    yield '};'
    yield 'static constexpr Entry entries[] = {'
    for pc, n in sorted(owners.items()):
        yield f'    {{{literal(pc)}, {n}}},'
    yield '};'


def profile_inputs(folder, fde, roots):
    ranges = [tuple(map(int, row.split())) for row in fde.read_text().splitlines()]
    last = 0
    for lo, hi in ranges:
        if not last <= lo < hi < LIMIT:
            raise ValueError('invalid function ranges')
        last = hi
    with (folder / 'functions.csv').open() as f:
        ranks = sorted(csv.DictReader(f), key=lambda r: -int(r['train']))
    seeds = []
    for row in ranks:
        owner = int(row['owner'])
        if not 0 <= owner <= len(ranges):
            raise ValueError('invalid function owner')
        if owner and int(row['train']) > 0:
            seeds.append(ranges[owner - 1][0])
    stream = {}
    with (folder / 'blocks.jsonl').open() as f:
        for line in f:
            row = json.loads(line)
            pc = int(row['pc'])
            data = bytes.fromhex(row['hex'])
            if not 0 < pc < LIMIT or len(data) > 4096 or pc + len(data) >= LIMIT:
                raise ValueError('invalid code range')
            for offset, byte in enumerate(data):
                if stream.setdefault(pc + offset, byte) != byte:
                    raise ValueError('conflicting code bytes')

    def fetch(pc):
        raw = bytearray()
        for p in range(pc, pc + 15):
            if p not in stream:
                break
            raw.append(stream[p])
        return bytes(raw)

    return seeds[:roots], fetch


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    source = cli.add_mutually_exclusive_group(required=True)
    source.add_argument('--raw', type=Path)
    source.add_argument('--profile', type=Path)
    cli.add_argument('--base', type=lambda x: int(x, 0))
    cli.add_argument('--entry', type=lambda x: int(x, 0), action='append')
    cli.add_argument('--fde', type=Path)
    cli.add_argument('--roots', type=int, default=64)
    cli.add_argument('--limit', type=int, default=128, help='maximum instructions per region')
    cli.add_argument('--all', action='store_true', help='also accept short unlinked profile entries')
    cli.add_argument('--output', type=Path, required=True)
    args = cli.parse_args()
    if not (1 <= args.limit <= 512 and 1 <= args.roots <= 512):
        cli.error('expected limits in [1,512]')
    if args.raw:
        if args.base is None or not args.entry or args.fde or len(args.entry) > args.roots:
            cli.error('provide --base and --entry for each raw root')
        data = args.raw.read_bytes()
        end = args.base + len(data)
        if not 0 <= args.base < end < LIMIT or not all(args.base <= x < end for x in args.entry):
            cli.error('invalid raw range or entry')
        seeds = args.entry

        def fetch(pc):
            return data[pc - args.base:pc - args.base + 15] if args.base <= pc < end else b''
    else:
        if args.base is not None or args.entry or not args.fde:
            cli.error('profile mode requires --fde, no --base or --entry')
        seeds, fetch = profile_inputs(args.profile, args.fde, args.roots)
    regions = []
    for root in dict.fromkeys(seeds):
        code = region(fetch, root, args.limit)
        if code and (args.raw or args.all or useful(code)):
            regions.append(code)
        elif args.raw:
            cli.error('raw root rejected')
    if not regions:
        cli.error('no eligible regions')
    import os
    os.umask(0o077)
    with args.output.open('x') as f:
        for line in render(regions):
            print(line, file=f)
    print(f'{len(regions)} regions, {len(set().union(*regions))} unique instruction PCs')


if __name__ == '__main__':
    main()
