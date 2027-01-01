#!/usr/bin/env python3
"""Inspect later blockers after strict shader translation stops. Private, offline reports only."""
import argparse
import collections
import csv
import heapq
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
from dataclasses import dataclass


@dataclass(frozen=True)
class Step:
    pc: int
    size: int
    family: str
    op: str
    mentioned: bool
    reads: tuple
    writes: tuple
    target: object
    shape: str
    form: str

    @classmethod
    def parse(cls, row):
        _, pc, size, family, op, seen, reads, writes, target, shape, form = row
        regs = lambda s: tuple(s.split(',')) if s else ()
        if seen not in ('0', '1') or int(size) not in range(4, 21, 4):
            raise ValueError('invalid step metadata')
        return cls(int(pc), int(size), family, op, seen == '1', regs(reads),
                   regs(writes), int(target) if target else None, shape, form)


def edges(step):
    if step.target is not None:
        yield step.target
    if step.op not in ('SBranch', 'SEndpgm', 'SSetpcB64', 'SRfeB64'):
        yield step.pc + step.size


def risks(s):
    # Source presence is only a hint. A matching name cannot establish support
    # for this instruction's operands, effects or resource provenance.
    result = []
    if s.family in ('MUBUF', 'MTBUF') and ('src2=ScalarRegister' in s.form or 'src2=Vcc' in s.form):
        result.append('scalar_buffer_offset')
    if not s.mentioned:
        result.append('unlisted_opcode')
    if s.shape and (s.shape not in ('2d', '3d') or
                    (s.op.startswith('ImageLoad') and s.shape == '3d')):
        result.append('image_' + s.shape)
    if s.target is not None and s.target <= s.pc:
        result.append('back_edge')
    if s.op in ('SSetpcB64', 'SSwappcB64'):
        result.append('indirect_transfer')
    if 'unknown' in s.reads + s.writes:
        result.append('unknown_register_range')
    if s.op.startswith('BufferLoad') and ('idxen' not in s.form or 'offen' in s.form):
        result.append('buffer_address_mode')
    return result


def contexts(steps):
    """Textual hints. The linear last writer is not a reaching-definition proof at a join."""
    last, pending = {}, {}
    guards, issued, retired = [], 0, 0
    for pc, s in steps.items():
        guards = [g for g in guards if g.target > pc]
        hints = []
        if guards:
            if s.family == 'SMEM':
                hints.append('conditional_scalar_read')
            elif s.family in ('MIMG', 'MUBUF', 'MTBUF', 'VINTRP', 'EXP'):
                hints.append('conditional_vector_operation')
        if s.op.startswith('SCbranchVcc'):
            hints.append('wave_vote')
        if s.op.startswith('VCmp') and (':abs' in s.form or ':neg' in s.form):
            hints.append('compare_modifier')
        if s.op in ('VWritelaneB32', 'VReadlaneB32'):
            hints.append('lane_provenance')
        if s.family == 'EXP' and (', compressed,' in s.form or
                                  ('target=0' in s.form and 'mask=15' not in s.form)):
            hints.append('export_requires_draw')
        descriptor = re.search(r'(sampler|buffer)=s(\d+)', s.form)
        if descriptor:
            base = int(descriptor[2])
            defs = [last.get(f's{n}') for n in range(base, base+4)]
            if any(defs) and (not all(x is defs[0] for x in defs) or defs[0].family != 'SMEM'):
                hints.append(descriptor[1] + '_descriptor_rewritten')
        if s.op == 'SWaitcnt':
            match = re.search(r'vmcnt=(\d+)', s.form)
            if match:
                count = int(match[1])
                retired = max(retired, issued-count)
                pending = {r:n for r,n in pending.items() if n > retired}
        if any(r in pending for r in s.reads):
            hints.append('pending_vm_read')
        if s.family in ('MIMG', 'MUBUF', 'MTBUF') and s.writes:
            # All VMEM loads retire the same issue-ordered prefix.
            issued += 1
            for r in s.writes:
                if r.startswith('v'):
                    pending[r] = issued
        yield s, hints, guards, last
        if s.op.startswith('SCbranchExec') and s.target is not None and s.target > pc:
            guards.append(s)
        for r in s.writes:
            last[r] = s


def branch_writer(steps, parents, pc, register):
    """Find a unique last recorded definition on all incoming local paths."""
    seen, writers = {pc}, set()
    pending = [pc]
    while pending:
        here = pending.pop()
        if here == 0:
            writers.add("entry")
        for before in parents[here]:
            if before in seen:
                continue
            seen.add(before)
            step = steps[before]
            if 'unknown' in step.writes:
                return 'unknown'
            if register in step.writes:
                writers.add(f'{step.op}@{before}')
            else:
                pending.append(before)
    if len(writers) > 1:
        return 'ambiguous'
    return next(iter(writers), 'unknown')


def required_branches(steps, site):
    """Conditional edges common to all decoded paths up to the first visit to site.

    Propagate edge sets from entry and intersect at joins. Once discovered,
    each incoming set can only shrink, including across a back edge. A path
    requirement says nothing about the actual value of EXEC, VCC or SCC.
    """
    if 0 not in steps or site not in steps:
        return 'incomplete', '', ''
    parents = collections.defaultdict(set)
    incoming = {0: frozenset()}
    queue = collections.deque([0])
    while queue:
        pc = queue.popleft()
        if pc == site:
            continue
        step = steps[pc]
        conditional = step.op.startswith('SCbranch')
        if (step.op in ('SSetpcB64', 'SSwappcB64', 'SRfeB64') or
                (step.target is not None) != (conditional or step.op == 'SBranch')):
            return 'incomplete', '', ''
        for dest in edges(step):
            if dest not in steps:
                return 'incomplete', '', ''
            parents[dest].add(pc)
            required = incoming[pc]
            if conditional and step.target != pc + step.size:
                required = required | {(pc, dest)}
                # Avoid quadratic storage on long chains of unique guards.
                if len(required) > 128:
                    return 'limit', '', ''
            if dest in incoming:
                required = incoming[dest] & required
                if required == incoming[dest]:
                    continue
            incoming[dest] = required
            queue.append(dest)
    if site not in incoming:
        return 'unreachable', '', ''
    outcomes, definitions = [], []
    for pc, dest in sorted(incoming[site]):
        guard = steps[pc]
        arm = 'taken' if dest == guard.target else 'fallthrough'
        outcomes.append(f'{guard.op}@{pc}:{arm}->{dest}')
        for reg in guard.reads:
            writer = branch_writer(steps, parents, pc, reg)
            definitions.append(f'{pc}:{reg}={writer}')
    return 'local', ' '.join(outcomes), ' '.join(definitions)


def dependencies(steps, roots):
    """May-depend analysis over decoded local edges. Union at joins, kill at writes.

    State is confined to this allocation. A finite set of origin PCs makes
    loops converge. Cap very large unions conservatively instead of dropping them.
    """
    # Keep full register maps at joins. A single-entry forward edge can
    # transfer ownership directly, avoiding a map copy at each linear PC.
    joins = collections.Counter(dest for step in steps.values() for dest in edges(step))
    joins[0] += 1
    pending = [0]
    queued = {0}
    states = {0: {}}
    uses = {}
    missing = set()
    while pending:
        pc = heapq.heappop(pending)
        queued.remove(pc)
        s = steps[pc]
        incoming = states[pc] if joins[pc] > 1 else states.pop(pc)
        sources = frozenset().union(*(incoming.get(r, ()) for r in s.reads))
        if -1 in sources or len(sources) > 24:
            sources = frozenset({-1})
        uses[pc] = sources
        output = sources | {pc} if pc in roots else sources
        after = incoming.copy() if joins[pc] > 1 else incoming
        for reg in s.writes:
            if output:
                after[reg] = output
            else:
                after.pop(reg, None)
        for dest in edges(s):
            if dest not in steps:
                missing.add(pc)
                continue
            if dest not in states:
                states[dest] = after.copy() if s.target is not None else after
                changed = True
            else:
                changed = False
                into = states[dest]
                for reg, origins in after.items():
                    current = into.get(reg, frozenset())
                    if -1 in current or origins <= current:
                        continue
                    merged = origins | current
                    into[reg] = frozenset({-1}) if -1 in merged or len(merged) > 24 else merged
                    changed = True
            if changed and dest not in queued:
                heapq.heappush(pending, dest)
                queued.add(dest)
    return uses, missing


def evidence(reason, step):
    low = reason.lower()
    if 'unproven pixel scalar' in low:
        return 'wave_activity'
    if 'render state' in low or 'destination masks' in low:
        return 'draw_state'
    if 'wave size' in low:
        return 'wave_size'
    if 'undefined' in low or 'pixel input' in low:
        return 'input_layout'
    if 'program base' in low or 'user register' in low:
        return 'program_and_user_data'
    if 'descriptor' in low:
        return 'descriptor'
    if step:
        hints = risks(step)
        if hints:
            return hints[0]
        if step.family == 'SMEM':
            return 'scalar_read'
        if step.family in ('MIMG', 'MUBUF', 'MTBUF'):
            return 'resource_operands'
        if step.family == 'EXP':
            return 'export_state'
        if step.target is not None:
            return 'branch'
    return 'operand_or_state'


def parse_stream(stream, names):
    steps, checks = {}, {}
    end = cursor = 0
    for line in stream.splitlines():
        row = line.split('\t')
        if cursor == len(names):
            raise ValueError('extra probe data')
        if row[0] == 'T':
            step = Step.parse(row)
            if step.pc != end:
                raise ValueError('non-contiguous instruction stream')
            steps[end] = step
            end += step.size
            continue
        if len(row) < 2 or row[1] != names[cursor]:
            raise ValueError('probe allocation mismatch')
        if row[0] == 'R':
            _, _, phase, status, location, op, _, _, _, reason = row
            if phase not in ('decode', 'ir32', 'ir64', 'direct_msl', 'metal'):
                raise ValueError('unknown probe phase')
            if status not in ('ok', 'failed', 'skipped', 'not_applicable', 'blocked'):
                raise ValueError('unknown probe status')
            checks.setdefault(phase, []).append((status, location, op, reason))
        elif row[0] == 'B':
            continue
        elif row[0] == 'END':
            if 'decode' not in checks:
                raise ValueError('missing decoder result')
            if checks['decode'][0][0] == 'ok':
                if not steps or int(checks['decode'][0][-1]) != len(steps):
                    raise ValueError('use a shader_probe build with --steps support')
                if any(len(checks.get(k, [])) != 1 for k in ('ir32', 'ir64', 'direct_msl')):
                    raise ValueError('incomplete probe result')
            yield steps, checks
            cursor += 1
            steps, checks, end = {}, {}, 0
        else:
            raise ValueError('invalid probe record')
    if cursor != len(names):
        raise ValueError('truncated probe result')


def scan(steps, checks):
    problems, signals, evidence_rows = [], {}, []
    first_pc = None
    for phase, observations in checks.items():
        for status, pc, op, reason in observations:
            if status != 'failed':
                continue
            site = int(pc) if pc else None
            s = steps.get(site)
            category = evidence(reason, s) if phase == 'direct_msl' else phase
            problems.append((phase, pc, op, category, reason))
            if phase == 'direct_msl':
                first_pc = site
    if not steps or 'direct_msl' not in checks or checks['direct_msl'][0][0] != 'failed':
        return problems, [], 0, evidence_rows
    for step, hints, guards, writers in contexts(steps):
        pc = step.pc
        if pc == first_pc:
            defs = ' '.join(f'{r}={writers[r].op}@{writers[r].pc}' if r in writers
                            else f'{r}=entry' for r in step.reads)
            bounds = ' '.join(f'{g.op}@{g.pc}->{g.target}' for g in guards)
            evidence_rows.append((pc, step.op, ' '.join(risks(step) + hints), bounds, defs, step.form,
                                  *required_branches(steps, pc)))
        if first_pc is None or pc > first_pc:
            signals[pc] = risks(step) + hints
    roots = {pc for pc, why in signals.items() if why}
    if first_pc is not None:
        roots.add(first_pc)
    uses, missing = dependencies(steps, roots)
    events = []
    for pc, s in steps.items():
        if pc not in uses:
            continue
        kinds = signals.get(pc, []).copy()
        if pc == first_pc:
            kinds.append('confirmed_stop')
        if pc in missing:
            kinds.append('incomplete_control_flow')
        if not kinds and not uses[pc]:
            continue
        for why in kinds or ['downstream_use']:
            source = ' '.join('many' if x == -1 else str(x) for x in sorted(uses[pc]))
            events.append((pc, s.family, s.op, why, source, ' '.join(s.reads),
                           ' '.join(s.writes), s.shape, s.form))
    return problems, events, len(steps) - len(uses), evidence_rows


def load_inputs(args):
    streams = []
    if args.manifest:
        if args.files or not args.root:
            raise ValueError('--manifest requires --root and no positional inputs')
        with args.manifest.open(encoding='utf-8-sig') as f:
            for row in csv.DictReader(f):
                name = row['shader_id']
                if not re.fullmatch(r'(pixel|primitive|vertex)-[a-zA-Z0-9_-]+', name) or name.split('-')[0] != row['stage']:
                    raise ValueError('bad graphics stage or id')
                streams.append((args.root / (name + '.bin'), row['sha256'], row.get('saved_resource', '')))
    else:
        if args.root:
            raise ValueError('supply a manifest to use --root')
        streams = [(p, None, 'yes' if args.snapshot else '') for p in args.files]
    if not streams and not args.snapshot:
        raise ValueError('no raw graphics inputs selected')
    seen = set()
    for path, digest, saved in streams:
        if (path.is_symlink() or not path.is_file() or
                not re.fullmatch(r'(pixel|primitive|vertex)-[a-zA-Z0-9_-]+\.(bin|rdna)', path.name)):
            raise ValueError('expected a stage-labelled regular graphics allocation')
        if not 0 < path.stat().st_size <= 524288 or path.stat().st_size % 4:
            raise ValueError('invalid allocation size')
        code = path.read_bytes()
        actual = hashlib.sha256(code).hexdigest()
        if digest is not None and digest != actual:
            raise ValueError('allocation digest mismatch')
        key = (path.name.split('-')[0], actual)
        if key in seen:
            continue
        seen.add(key)
        yield key, saved, code


def probe_batches(args):
    inputs = iter(load_inputs(args))
    with tempfile.TemporaryDirectory() as tmp:
        seq = 0
        while True:
            batch, size = [], 0
            while len(batch) < 32 and size < 262144:
                item = next(inputs, None)
                if item is None:
                    break
                (stage, sha), saved, code = item
                seq += 1
                path = Path(tmp) / f'{stage}-{seq:06}.bin'
                path.write_bytes(code)
                batch.append((stage, sha, saved, path))
                size += len(code)
            if not batch:
                return
            paths = [r[3] for r in batch]
            result = subprocess.run([args.probe.resolve(), '--no-metal', '--steps', *paths],
                                    capture_output=True, text=True, check=True, timeout=args.timeout)
            reports = list(parse_stream(result.stdout, [p.name for p in paths]))
            for (stage, sha, saved, path), (steps, checks) in zip(batch, reports):
                path.unlink()
                yield (stage, sha, saved), steps, checks


def compare(previous, state, pc, op, predicted):
    if previous is None:
        return 'new'
    before = previous['direct_msl']
    if before != 'failed':
        if before == state:
            return 'retained'
        return 'regression' if before == 'ok' else 'changed'
    if state == 'ok':
        return 'translated'
    if state != 'failed' or pc == '' or not previous['pc_bytes']:
        return 'unlocated'
    if int(pc) == int(previous['pc_bytes']):
        return 'same' if op == previous['opcode'] else 'changed'
    if int(pc) < int(previous['pc_bytes']):
        return 'earlier'
    return 'predicted_later' if (str(pc), op) in predicted else 'later'


def parse_indexed_plan(line, size):
    fields = line.split('\t')
    if fields == ['unplanned']:
        return dict(status='rejected')
    if len(fields) == 2 and fields[0] == 'unplanned' and fields[1].isdigit():
        return dict(status='rejected', word=int(fields[1]))
    if (len(fields) >= 4 and fields[0] == 'indexed' and
            all(field.isdigit() for field in fields[1:])):
        wait, count, *draws = map(int, fields[1:])
        if (wait < size and 0 < count <= size and len(draws) <= 4096 and
                draws == sorted(set(draws)) and wait not in draws and wait < draws[-1] < size):
            return dict(status='planned', render_wait_word=wait, effects=count, draw_words=draws)
    raise ValueError('invalid indexed plan response')


def indexed_program_pairs(line, draws, resources, records):
    # The C++ resolver supplies resource indices only. Match both pieces
    # against the independently registered header and code in this request.
    fields = line.split('\t')
    if (fields[0] != 'pairs' or len(fields) != 1 + len(draws)*4 or
            not all(x.isdigit() and int(x) < len(resources) for x in fields[1:])):
        raise ValueError('invalid indexed program response')
    positions = iter(resources[int(x)][2] for x in fields[1:])
    registered = {(r[3], r[-2], r[-1]): r[2] for r in records if r[6] == 'submission'}
    pairs = []
    for word in draws:
        match = {'word': word}
        for stage in ('primitive', 'pixel'):
            key = stage, next(positions), next(positions)
            if key not in registered:
                return None
            match[stage] = registered[key]
        pairs.append(match)
    return pairs


def snapshot_inputs(args, folder):
    """Pin one exact capture and keep registrations, CPU roots and dispatches distinct."""
    import analyze_gpu_submission as gpu
    import analyze_shaders as audit

    path = args.snapshot
    if args.files or args.manifest or args.root:
        raise ValueError('a snapshot cannot be combined with raw inputs')
    if path.is_symlink() or not path.is_file() or path.suffix not in ('.ps5s', '.ps5c'):
        raise ValueError('expected one regular .ps5s or .ps5c file')
    data = audit.read_small(path, gpu.MAX_BYTES + 40)
    compute = path.suffix == '.ps5c'
    if compute:
        audit.compute_calls.unpack(data, gpu)
    meta, _, _, resources = gpu.decode(data[40:] if compute else data)
    meta.update(kind=path.suffix[1:], file_sha256=hashlib.sha256(data).hexdigest())
    if not compute:
        result = subprocess.run([args.probe.resolve(), '--no-metal', '--steps-submission'],
                                input=data, capture_output=True, timeout=args.timeout, check=True)
        lines = result.stdout.decode('ascii').splitlines()
        if len(lines) not in (1, 2, 3):
            raise ValueError('invalid submission response')
        if len(lines) >= 2:
            meta['indexed_display_plan'] = parse_indexed_plan(lines[1], meta['words'])
        fields = lines[0].split('\t')
        if len(fields) == 2 and fields[0] == 'reduced' and fields[1].isdigit():
            meta['command_reduction'] = dict(status='reduced', draws=int(fields[1]))
        elif (len(fields) == 3 and fields[0] == 'blocked' and fields[1].isdigit()
              and re.fullmatch(r'[a-z][a-z0-9_]{0,79}', fields[2])):
            meta['command_reduction'] = dict(status='blocked', word=int(fields[1]), reason=fields[2])
        else:
            raise ValueError('invalid command reduction response')
    sealed = folder / ('capture' + path.suffix)
    sealed.write_bytes(data)
    options = argparse.Namespace(inputs=[sealed], stage=None, inventory_only=False, no_metal=True,
                                 quiet=True, probe=args.probe, timeout=args.timeout, batch_size=32,
                                 live_index=None, repo=None, pixel_draws=False)
    proofs = {}
    shaders, sources, records = audit.discover(options, folder, proofs)
    if len(sources) != 1 or sources[0][3] != 'ok' or not shaders:
        detail = f"resources={meta['resources']} registrations={len(records)}"
        if not compute:
            reduction = meta['command_reduction']
            if reduction['status'] == 'blocked':
                detail += f" blocked={reduction['reason']} word={reduction['word']}"
            else:
                detail += f" reduced_draws={reduction['draws']}"
        raise ValueError(f'missing or invalid shader registration in snapshot ({detail})')
    plan = meta.get('indexed_display_plan', {})
    if plan.get('status') == 'planned':
        plan['program_pairs'] = (indexed_program_pairs(lines[2], plan['draw_words'], resources, records)
                                 if len(lines) == 3 else None)
    elif not compute and len(lines) == 3:
        raise ValueError('indexed programs require a display plan')
    audit.analyze(options, shaders)
    report_dir = folder / 'request'
    report_dir.mkdir()
    report = audit.write_report(report_dir, options, shaders, sources, records, proofs)
    if report['status'] != 'complete':
        raise ValueError('incomplete snapshot analysis')
    meta['request_shader_failures'] = report['unique_shaders_with_failures']
    meta['request_shader_count'] = len(shaders)
    args.files = [s.path for s in shaders if s.stage in ('pixel', 'vertex', 'primitive')]
    return meta, report_dir


def run(args, snapshot=None, request_report=None):
    before, predictions = {}, collections.defaultdict(set)
    if args.against:
        baseline = json.loads((args.against/'summary.json').read_text())
        if baseline.get('snapshot', {}).get('file_sha256') != (snapshot or {}).get('file_sha256'):
            raise ValueError('snapshot identity differs from baseline')
        with (args.against/'allocations.csv').open() as f:
            for row in csv.DictReader(f):
                key = row['stage'], row['sha256']
                if key in before:
                    raise ValueError('duplicate baseline allocation')
                before[key] = row
        if len(before) != baseline['allocations']:
            raise ValueError('incomplete baseline')
        with (args.against/'steps.csv').open() as f:
            for row in csv.DictReader(f):
                if row['finding'] not in ('downstream_use', 'confirmed_stop', 'incomplete_control_flow'):
                    predictions[row['stage'], row['sha256']].add((row['pc_bytes'], row['opcode']))
    root = args.out
    root.mkdir(mode=0o700)
    regressions = []
    if args.against and snapshot:
        old = baseline['snapshot']
        if (old.get('command_reduction', {}).get('status') == 'reduced' and
                snapshot.get('command_reduction', {}).get('status') == 'blocked'):
            regressions.append(('snapshot', snapshot['file_sha256'], 'command_reduction'))
        if old['request_shader_failures'] < snapshot['request_shader_failures']:
            regressions.append(('snapshot', snapshot['file_sha256'], 'request_shader_failures'))
    counts, changes, checks_total = (collections.Counter() for _ in range(3))
    buckets = collections.defaultdict(set)
    matched, total, omitted = set(), 0, 0
    keys = ['stage', 'sha256', 'saved_resource']
    with (root/'allocations.csv').open('x', newline='') as a, (root/'failures.csv').open('x', newline='') as f, \
            (root/'context.csv').open('x', newline='') as c, (root/'steps.csv').open('x', newline='') as s:
        context = csv.writer(c)
        context.writerow(keys + ['pc_bytes', 'opcode', 'hints', 'enclosing_exec_branches', 'linear_last_writers',
                                 'form', 'local_path_status', 'required_branch_edges', 'branch_input_writers'])
        alloc, failures, events = map(csv.writer, (a, f, s))
        alloc.writerow(keys + ['decode', 'ir32', 'ir64', 'direct_msl', 'pc_bytes', 'opcode', 'change', 'decoded', 'outside_local_graph'])
        failures.writerow(keys + ['phase', 'pc_bytes', 'opcode', 'category', 'diagnostic'])
        events.writerow(keys + ['pc_bytes', 'family', 'opcode', 'finding', 'depends_on_pc', 'reads', 'writes', 'shape', 'form'])
        for identity, steps, checks in probe_batches(args):
            total += 1
            key = identity[:2]
            problems, signals, skipped, details = scan(steps, checks)
            for row in details:
                context.writerow([*identity, *row])
            omitted += skipped
            status, pc, op, _ = checks.get('direct_msl', [('blocked', '', '', '')])[0]
            change = compare(before.get(key), status, pc, op, predictions.get(key, ()))
            if key in before:
                matched.add(key)
            changes[change] += 1
            counts[status] += 1
            phases = [checks.get(k, [('blocked',)])[0][0] for k in ('decode', 'ir32', 'ir64')]
            for k, v in zip(('decode', 'ir32', 'ir64'), phases):
                checks_total[k + '_' + v] += 1
            if key in before:
                for phase, result in zip(('decode', 'ir32', 'ir64', 'direct_msl'), phases + [status]):
                    if before[key][phase] == 'ok' and result != 'ok':
                        regressions.append((*key, phase))
            alloc.writerow([*identity, *phases, status, pc, op, change, len(steps), skipped])
            for finding in problems:
                failures.writerow([*identity, *finding])
                phase, _, name, category, _ = finding
                buckets['confirmed', identity[0], name, category].add(key)
            for event in signals:
                events.writerow([*identity, *event])
                if event[3] not in ('downstream_use', 'confirmed_stop', 'incomplete_control_flow'):
                    buckets['candidate', identity[0], event[2], event[3]].add(key)
    with (root/'groups.csv').open('x', newline='') as g:
        out = csv.writer(g)
        out.writerow(['evidence', 'stage', 'opcode', 'category', 'allocations'])
        for key in sorted(buckets, key=lambda k: (k[0] != 'confirmed', -len(buckets[k]), k)):
            out.writerow([*key, len(buckets[key])])
    with (root/'regressions.csv').open('x', newline='') as f:
        writer = csv.writer(f)
        writer.writerow(['stage', 'sha256', 'lost_phase'])
        writer.writerows(regressions)
    summary = dict(allocations=total, lost_checks=len(regressions), direct_msl=counts, phases=checks_total, changes=changes,
                   matched_baseline=len(matched), baseline_only=len(before)-len(matched),
                   instructions_outside_local_graph=omitted, metal_executed=False,
                   probe_sha256=hashlib.sha256(args.probe.read_bytes()).hexdigest())
    if snapshot:
        shutil.copytree(request_report, root/'request')
        summary['snapshot'] = snapshot
    (root/'summary.json').write_text(json.dumps(summary, indent=2) + '\n')
    return summary


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--probe', type=Path, required=True)
    p.add_argument('--out', type=Path, required=True)
    p.add_argument('--against', type=Path)
    p.add_argument('--fail-on-regression', action='store_true',
                   help='exit 3 on a lost pass or missing baseline allocation')
    p.add_argument('--manifest', type=Path)
    p.add_argument('--root', type=Path)
    p.add_argument('--snapshot', type=Path, help='one verified PS5S submission or PS5C compute request')
    p.add_argument('--timeout', type=int, default=60)
    p.add_argument('files', nargs='*', type=Path)
    args = p.parse_args()
    if args.timeout <= 0:
        p.error('timeout must be positive')
    if args.fail_on_regression and not args.against:
        p.error('--fail-on-regression requires --against')
    os.umask(0o077)
    try:
        out = args.out
        if out.exists() or out.is_symlink():
            raise ValueError('choose a new output directory')
        out.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=out.parent) as temp:
            args.out = Path(temp)/'report'
            if args.snapshot:
                meta, report = snapshot_inputs(args, Path(temp))
                summary = run(args, meta, report)
            else:
                summary = run(args)
            if out.exists() or out.is_symlink():
                raise ValueError('output appeared during analysis')
            args.out.rename(out)
        print(json.dumps(summary))
        if args.fail_on_regression and (summary['lost_checks'] or summary['baseline_only']):
            p.exit(3)
    except (OSError, ValueError, KeyError, subprocess.SubprocessError) as error:
        p.exit(2, f'{error}\n')


if __name__ == '__main__':
    main()
