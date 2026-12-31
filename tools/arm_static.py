"""Discover bounded x86-64 control flow in one loader-verified RX image."""
from collections import defaultdict, deque
from contextlib import contextmanager
import ctypes as c
from types import MappingProxyType

from capstone import (CS_API_MAJOR, CS_GRP_BRANCH_RELATIVE, CS_GRP_CALL, CS_GRP_INT, CS_GRP_IRET,
                      CS_GRP_JUMP, CS_GRP_PRIVILEGE, CS_GRP_RET, CsError, _cs, _cs_insn)
from capstone.x86_const import (X86_INS_JMP, X86_INS_LJMP, X86_INS_UD0, X86_INS_UD1,
                                X86_INS_UD2, X86_INS_XABORT, X86_OP_IMM)
from fex_regions_aot import decoder, valid_text_range


MAX_METADATA_PROPOSALS = 1_000_000
MAX_PROVIDER_PROPOSALS = 500_000

_STOP = {CS_GRP_RET, CS_GRP_IRET, CS_GRP_INT, CS_GRP_PRIVILEGE}
_TRAPS = {X86_INS_UD0, X86_INS_UD1, X86_INS_UD2, X86_INS_XABORT}
_BRANCH = {CS_GRP_CALL, CS_GRP_JUMP, CS_GRP_BRANCH_RELATIVE}


class _ProviderRows(tuple):
    """Tuple of reachable blocks with a read-only check against the current decode."""

    def __new__(cls, rows, compatible):
        view = super().__new__(cls, rows)
        view.compatible = compatible
        view.callbacks = defaultdict(set)
        return view


@contextmanager
def _reader(data, base):
    """Borrow one Capstone decode record at a time without copying its detail union."""
    # The Capstone 5 Python wrapper lacks iterator bindings. Use the same
    # library, handle and ABI types as its cs_disasm binding.
    if CS_API_MAJOR != 5 or not decoder.detail:
        raise ValueError('static discovery requires Capstone 5 with instruction details')
    handle = c.c_size_t
    record = c.POINTER(_cs_insn)
    alloc = c.CFUNCTYPE(record, handle)(('cs_malloc', _cs))
    step = c.CFUNCTYPE(c.c_bool, handle, c.POINTER(c.c_void_p), c.POINTER(c.c_size_t),
                       c.POINTER(c.c_uint64), record)(('cs_disasm_iter', _cs))
    buffer = alloc(decoder.csh)
    if not buffer:
        raise MemoryError
    try:
        raw = buffer.contents
        start = c.cast(data, c.c_void_p).value
        cursor, remaining, address = c.c_void_p(), c.c_size_t(), c.c_uint64()

        def read(pc):
            if address.value != pc:
                offset = pc - base
                cursor.value = start + offset
                remaining.value = len(data) - offset
                address.value = pc
            if step(decoder.csh, cursor, remaining, address, buffer):
                return raw
            if status := _cs.cs_errno(decoder.csh):
                raise CsError(status)

        yield read
    finally:
        _cs.cs_free(buffer, 1)


def discover(data, base, entry, limit=None, *, stats=None, seeds=(), providers=(),
             instructions=None):
    """Return unweighted rows for arm_native.inventory, from entry and proven seeds.

    A decoded instruction may still require checked execution. Leave lowering
    to inventory. A decode failure ends its path and spends one work unit.
    By default exhaust reachable paths. An explicit positive limit bounds
    attempts across the entry, metadata seeds and discovery providers.
    An optional instructions dict receives the validated decodes for inventory.
    Read-only provider views include the terminal branch (ID, immediate target
    or None) or None for non-branches. A provider can also check compatible(offset,
    size) before proposing a group of starts. Returned rows omit these transient hints.
    """
    if (not isinstance(data, (bytes, bytearray)) or
            any(type(v) is not int for v in (base, entry)) or
            not valid_text_range(base, len(data)) or not base <= entry < base + len(data) or
            (limit is not None and (type(limit) is not int or limit <= 0))):
        raise ValueError('invalid image range or instruction budget')
    data = bytes(data)
    # Each attempted start permanently marks at least one byte, including
    # invalid decodes and rejected optional starts. No offset is tried twice.
    if limit is None:
        limit = len(data)
    end = base + len(data)
    # 1..15 are decoded lengths. A queued start reserves its boundary even
    # if a different path decodes the containing bytes first.
    queued, interior, invalid = 16, 17, 18
    mark = bytearray(len(data))
    pending = deque()
    leaders = {}
    decoded = []
    branches = {}
    if instructions is not None:
        from arm_decode import Snapshot
        retain = Snapshot()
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
                raw = read(pc)
                if not raw or not raw.id:
                    mark[pos] = invalid
                    counts['invalid'] += 1
                    break
                size = raw.size
                detail = raw.detail.contents
                groups = detail.groups[:detail.groups_count]
                branch = not _BRANCH.isdisjoint(groups)
                target = None
                if branch:
                    x86 = detail.arch.x86
                    if x86.op_count == 1 and x86.operands[0].type == X86_OP_IMM:
                        target = x86.operands[0].imm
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
                if instructions is not None:
                    instructions[pc] = retain(raw, groups, branch)
                pc += size
                if raw.id in _TRAPS or not _STOP.isdisjoint(groups):
                    break
                if branch:
                    if providers:
                        branches[pc] = (raw.id, target)
                    if target is not None:
                        counts['direct'] += 1
                        follow(target, 'direct')
                    else:
                        counts['indirect'] += 1
                    # A call's return PC is known even if its target is not.
                    if raw.id not in (X86_INS_JMP, X86_INS_LJMP):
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

    def compatible(offset, size):
        # A table must agree with established boundaries even if an independent
        # linear decode of its function chose a different instruction stream.
        if not 0 < size <= 15 or not 0 <= offset <= len(data) - size:
            return False
        return mark[offset] == size or not any(mark[offset:offset+size])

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
        changed = False
        for offset, source in sorted(roots):
            if mark[offset] in (interior, invalid):
                counts['skipped'] += 1
                continue
            pc = base + offset
            # Existing roots have already drained. A new source alone can
            # change a row, even when no new instructions are decoded.
            if source in leaders.get(pc, ()):
                continue
            changed = True
            follow(pc, source)
            drain(optional=True)
            if counts['capped']:
                break
        return changed

    providers = tuple(providers)
    with _reader(data, base) as read:
        follow(entry, 'entry')
        drain(optional=False)
        if not counts['capped']:
            extend((seeds,), MAX_METADATA_PROPOSALS)
        rows = snapshot()
        for _ in range(8):
            if not providers or counts['capped']:
                break
            # A new root may split a row. Its terminal branch is still
            # uniquely identified by the end of the decoded instruction.
            hints = (MappingProxyType(dict(r, branch=branches.get(r['pc'] + len(r['hex']) // 2)))
                     for r in rows)
            view = _ProviderRows(hints, compatible)
            batches = (provider(data, base, view) for provider in providers)
            if extend(batches, MAX_PROVIDER_PROPOSALS):
                # A new root can fail to decode and leave the rows unchanged.
                updated = snapshot()
                if rows != updated:
                    rows = updated
                    continue
            # A late predecessor can split the row that supplied an argument.
            # Only retain proofs from the stable pass, on accepted starts.
            if view.callbacks and not counts['capped']:
                for row in rows:
                    if facts := view.callbacks.get(row['pc'] - base):
                        row['callbacks'] = tuple(sorted(facts))
            break
        else:
            counts['capped'] = 1
    if stats is not None:
        stats.update(counts, decoded=len(decoded))
    return rows
