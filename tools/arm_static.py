"""Discover bounded x86-64 control flow in one loader-verified RX image."""
from collections import deque
from types import MappingProxyType

from capstone import (CS_GRP_BRANCH_RELATIVE, CS_GRP_CALL, CS_GRP_INT, CS_GRP_IRET,
                      CS_GRP_JUMP, CS_GRP_PRIVILEGE, CS_GRP_RET)
from capstone.x86_const import (X86_INS_JMP, X86_INS_LJMP, X86_INS_UD0, X86_INS_UD1,
                                X86_INS_UD2, X86_INS_XABORT, X86_OP_IMM)
from fex_regions_aot import decoder, valid_text_range


MAX_DECODE_ATTEMPTS = 5_000_000
MAX_METADATA_PROPOSALS = 1_000_000
MAX_PROVIDER_PROPOSALS = 500_000

_STOP = {CS_GRP_RET, CS_GRP_IRET, CS_GRP_INT, CS_GRP_PRIVILEGE}
_TRAPS = {X86_INS_UD0, X86_INS_UD1, X86_INS_UD2, X86_INS_XABORT}
_BRANCH = {CS_GRP_CALL, CS_GRP_JUMP, CS_GRP_BRANCH_RELATIVE}


def discover(data, base, entry, limit=MAX_DECODE_ATTEMPTS, *, stats=None, seeds=(), providers=()):
    """Return unweighted rows for arm_native.inventory, from entry and proven seeds.

    A decoded instruction may still require checked execution. Leave lowering
    to inventory. A decode failure ends its path and spends one work unit.
    """
    if (not isinstance(data, (bytes, bytearray)) or
            any(type(v) is not int for v in (base, entry, limit)) or
            not valid_text_range(base, len(data)) or not base <= entry < base + len(data) or
            not 0 < limit <= MAX_DECODE_ATTEMPTS):
        raise ValueError('invalid image range or instruction budget')
    data = bytes(data)
    end = base + len(data)
    # 1..15 are decoded lengths. A queued start reserves its boundary even
    # if a different path decodes the containing bytes first.
    queued, interior, invalid = 16, 17, 18
    mark = bytearray(len(data))
    pending = deque()
    leaders = {}
    decoded = []
    counts = dict(direct=0, indirect=0, continuations=0, external=0, invalid=0, skipped=0, capped=0)

    def follow(pc, source):
        if not base <= pc < end:
            counts['external'] += 1
            return
        pos = pc - base
        leaders.setdefault(pc, set()).add(source)
        if not mark[pos]:
            pending.append(pc)
            mark[pos] = queued

    def drain(*, optional):
        nonlocal limit
        while pending and not counts['capped']:
            pc = pending.popleft()
            mark[pc-base] = 0
            while pc < end and not mark[pc-base]:
                if not limit:
                    counts['capped'] = 1
                    break
                limit -= 1
                pos = pc - base
                insn = next(decoder.disasm(data[pos:pos+15], pc, 1), None)
                if not insn or not insn.id:
                    mark[pos] = invalid
                    counts['invalid'] += 1
                    break
                size = insn.size
                groups = insn.groups
                branch = not _BRANCH.isdisjoint(groups)
                args = insn.operands if branch else ()
                target = args[0].imm if len(args) == 1 and args[0].type == X86_OP_IMM else None
                if (any(mark[pos+1:pos+size]) or
                        (target is not None and base <= target < end and
                         (mark[target-base] == interior or pc < target < pc+size))):
                    if optional:
                        counts['skipped'] += 1
                        mark[pos] = invalid
                        break
                    raise ValueError('overlapping instructions')
                mark[pos] = size
                mark[pos+1:pos+size] = bytes([interior]) * (size-1)
                decoded.append(pc)
                pc += size
                if insn.id in _TRAPS or not _STOP.isdisjoint(groups):
                    break
                if branch:
                    if target is not None:
                        counts['direct'] += 1
                        follow(target, 'direct')
                    else:
                        counts['indirect'] += 1
                    # A call's return PC is known even if its target is not.
                    if insn.id not in (X86_INS_JMP, X86_INS_LJMP):
                        counts['continuations'] += 1
                        follow(pc, 'continuation')
                    break

    def snapshot():
        # A late backedge may identify a new entry in an earlier path. Split
        # there too, without decoding it twice or sweeping unvisited gaps.
        rows = []
        start = 0
        for i, pc in enumerate(decoded, 1):
            if i-start == 64 or i == len(decoded) or decoded[i] in leaders:
                first, last = decoded[start], pc + mark[pc-base]
                rows.append(dict(pc=first, hex=data[first-base:last-base].hex(),
                                 sources=tuple(sorted(leaders.get(first, ('split',))))))
                start = i
        return rows

    def extend(batches, budget):
        roots = set()
        proposals = 0
        for batch in batches:
            for offset, source in batch:
                proposals += 1
                if proposals > budget:
                    raise ValueError('too many static seeds')
                if type(offset) is not int or not isinstance(source, str) or not source:
                    raise ValueError('invalid static seed')
                if not 0 <= offset < len(data):
                    counts['skipped'] += 1
                    continue
                roots.add((offset, source))
        # Exhaust the mandatory paths first. A later optional start must
        # never reserve an interior byte ahead of an established instruction.
        for offset, source in sorted(roots):
            if mark[offset] in (interior, invalid):
                counts['skipped'] += 1
                continue
            follow(base + offset, source)
            drain(optional=True)
            if counts['capped']:
                break

    follow(entry, 'entry')
    drain(optional=False)
    if not counts['capped']:
        extend((seeds,), MAX_METADATA_PROPOSALS)
    providers = tuple(providers)
    rows = snapshot()
    if providers:
        for _ in range(8):
            if counts['capped']:
                break
            view = tuple(map(MappingProxyType, rows))
            extend((provider(data, base, view) for provider in providers), MAX_PROVIDER_PROPOSALS)
            updated = snapshot()
            if rows == updated:
                break
            rows = updated
        else:
            counts['capped'] = 1
    if stats is not None:
        stats.update(counts, decoded=len(decoded))
    return rows
