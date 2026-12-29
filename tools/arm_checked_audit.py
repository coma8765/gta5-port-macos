"""Reconcile private ARM checked events with rendered return counters. Print aggregates only."""
import argparse
from collections import Counter
import json
from pathlib import Path

from arm_runtime_criteria import WIDTHS, dispatches, ownership, require, uint
from static_coverage import identity, stage_offsets


def classifier(inventory):
    identity(inventory)
    base, size = inventory['base'], inventory['size']
    stages = stage_offsets(inventory)
    public = set(inventory['public_entries'])
    require(public <= set(inventory['emitted']), 'invalid public entries')

    def classify(pc):
        if not pc:
            return 'unknown'
        if not base <= pc < base + size:
            return 'outside'
        if pc in public:
            return 'public'
        for stage, label in [('discovered', 'undiscovered'), ('lowered', 'unsupported'),
                             ('emitted', 'unemitted')]:
            if pc - base not in stages[stage]:
                return label
        return 'interior'
    return classify


def ranked(lines, inventory, first, last):
    """Reconcile the two per-return rankings. A lookup is not an exit cause."""
    require(1 <= first <= last, 'invalid ranked window')
    classify = classifier(inventory)
    rows = {key: [] for key in ('ARM_NATIVE', 'ARM_OWNER', 'FEX_FRAME')}
    sites, current = [], {}
    by_calls, by_retired = [], []
    tags = tuple(rows) + ('ARM_CALLSITE', 'ARM_RESIDUAL')
    for line in lines:
        if line.partition(' ')[0].rstrip() not in tags:
            continue
        tag, *fields = line.split()
        require(line.endswith('\n'), 'partial ranked record')
        row = tuple(map(uint, fields))
        require(row and row[0] == len(sites)+1, 'invalid ranked sequence')
        if tag in rows:
            series = rows[tag]
            require(len(row) in WIDTHS[tag] and len(series) == len(sites) and
                    (not series or len(row) == len(series[0])), 'invalid counter sequence')
            series.append(row)
            if tag == 'FEX_FRAME':
                # Each list must be the top of their union in the producer's
                # order. A site present in both lists is charged only once.
                require(by_calls == sorted(current, key=lambda p: (-current[p][0], p))[:32] and
                        by_retired == sorted(current, key=lambda p: (-current[p][1], -current[p][0], p))[:12],
                        'inconsistent rankings')
                sites.append(current)
                current, by_calls, by_retired = {}, [], []
            continue
        callsite = tag == 'ARM_CALLSITE'
        require(len(row) == (6 if callsite else 5), 'invalid ranked row')
        _, pc, calls, *empty, retired, public = row
        order = by_calls if callsite else by_retired
        require(calls and public == (classify(pc) == 'public') and pc not in order and
                len(order) < (32 if callsite else 12), 'invalid ranked site')
        order.append(pc)
        previous = current.get(pc, (calls, retired, None))
        require(previous[:2] == (calls, retired), 'inconsistent ranked site')
        current[pc] = calls, retired, empty[0] if callsite else previous[2]
    require(not current and len(sites) >= last and all(len(r) == len(sites) for r in rows.values()),
            'incomplete ranked log')
    frames = list(dispatches(rows))
    ownership(dict(rows, ARM_DISPATCH_TRACE=[]), frames)

    totals, locations, residuals = Counter(), {}, []
    prior = (0, 0, 0, 0)
    for owner, frame, group in zip(rows['ARM_OWNER'], frames, sites, strict=True):
        seq, entries, calls, charges, retired, _ = frame
        adapter, requests = owner[2]-prior[2], owner[3]-prior[3]
        prior = owner

        def add(label, n, r, empty=None):
            # Owner attempts retire at most one instruction. An adapter may
            # retire several, so retain bounds unless ARM_CALLSITE measured it.
            lo, hi = max(0, n-r), n-int(bool(r))
            if not adapter:
                hi = n-r
            require(n >= 0 and r >= 0 and lo <= hi and
                    (empty is None or lo <= empty <= hi), 'inconsistent ranked counts')
            if first <= seq <= last:
                if empty is not None:
                    lo = hi = empty
                counts = dict(calls=n, retired=r, empty_min=lo, empty_max=hi)
                locations.setdefault(label, Counter()).update(counts)
                totals.update(counts)

        left, work = calls, retired
        for pc, (n, r, empty) in group.items():
            add(classify(pc), n, r, empty)
            left -= n
            work -= r
        if left:
            require(len(group) >= 32, 'missing uncapped sites')
            # Every unseen site had at least one call and retired at most
            # as much as the last row in the retirement ranking.
            require(work <= left * sorted(r for _, r, _ in group.values())[-12],
                    'retirements exceed ranking cutoff')
        add('unknown', left, work)
        if first <= seq <= last:
            totals.update(entries=entries, charges=charges, requests=requests)
            # PC zero pools overflow. Neither it nor the unseen tail has a
            # recoverable inventory location. Keep the two amounts separate.
            pooled, pooled_work, _ = group.get(0, (0, 0, None))
            residuals.append(dict(frame=seq, calls=left, retired=work,
                                  pooled_calls=pooled, pooled_retired=pooled_work))
    return dict(first=first, last=last, returns=last-first+1, totals=totals,
                locations=locations, residuals=residuals)


def validate_drain(events, stats, final):
    """Accept only a complete empty service return after the final snapshot."""
    if events:
        require(stats is not None and len(events) in (3, 4) and events[0] == ['S', 'service'],
                'incomplete service drain')
        probe, pc, lookup = events[1]
        require(probe == 'P' and uint(pc) and lookup == 'missing', 'unexpected drain lookup')
        require(all(len(record) == 7 for record in events[2:]), 'truncated drain call')
        budget = events[2][-2]
        require(uint(budget) > 0, 'invalid drain budget')
        for retry, record in enumerate(events[2:]):
            outcome = 'guard' if retry == len(events)-3 else 'memory'
            require(record == ['C', pc, pc, '0', str(retry), budget, outcome], 'invalid drain call')
    calls = len(events) - 2 if events else 0
    if stats is not None:
        require(isinstance(stats, dict) and stats['native_calls'] == final[3] + calls and
                stats['native_instructions'] == final[2], 'unbalanced shutdown')
    return calls


def analyze(lines, inventory, first, last, sites=None):
    require(1 < first <= last, 'need preceding return')
    classify = classifier(inventory)
    lengths = dict(inventory['block_lengths'])
    require(lengths.keys() == set(inventory['public_entries']) and
            all(type(n) is int and 1 <= n <= 64 for n in lengths.values()), 'invalid lengths')
    widths = dict(ARM_SCOPED_RET=(2,), **{k: WIDTHS[k] for k in ('ARM_NATIVE', 'ARM_OWNER', 'FEX_FRAME')})
    rows = {key: [] for key in widths}
    frames = {}
    totals, origins, steps, ends = Counter(), Counter(), Counter(), Counter()
    outcomes, locations, short = Counter(), Counter(), Counter()
    drain, stats = [], None
    seq = first - 2
    probe = service = expected = root = exit_pc = reason = None
    lookup = initial = None
    productive = False
    first_sites = set()
    for line in lines:
        if line.startswith('FEX_STATS '):
            require(seq == last and stats is None and line.endswith('\n'), 'invalid shutdown')
            stats = json.loads(line.partition(' ')[2])
            require(isinstance(stats, dict) and len(rows['FEX_FRAME']) == last, 'invalid shutdown')
            continue
        if not line.startswith(('ARM_AUDIT', 'ARM_NATIVE ', 'ARM_OWNER ', 'ARM_SCOPED_RET ', 'FEX_FRAME ')):
            continue
        require(line.endswith('\n'), 'partial record')
        tag, *fields = line.split()
        if tag in rows:
            require(len(fields) in widths[tag] and uint(fields[0]) == len(rows[tag])+1,
                    'invalid counter sequence')
            rows[tag].append(tuple(map(uint, fields)))
            continue
        require(tag == 'ARM_AUDIT', 'broken record')
        event, *args = fields
        if event == 'F':
            require(args == [str(seq+1)] and seq < last, 'invalid audit sequence')
            seq += 1
            frames[seq] = totals
            totals = Counter()
            continue
        # The final flip can be followed by service work while draining.
        # It has no next return and is outside both counter deltas.
        if seq == last:
            require(len(rows['FEX_FRAME']) == last and stats is None and len(drain) < 4, 'invalid drain')
            drain.append(fields)
            continue
        require(first <= seq+1 <= last, 'event outside window')
        if event == 'S':
            service, = args
            require(service in ('service', 'scoped', 'reused'), 'invalid service')
            totals['scoped'] += service == 'scoped'
            if root:
                ends['service'] += 1
            root = probe = reason = None
        elif event == 'N':
            start, target, count, why = args
            start, target, count = map(uint, (start, target, count))
            require(why in ('refused', 'dynamic', 'boundary'), 'invalid native exit')
            totals['probes'] += 1
            totals['entries'] += bool(count)
            totals['charges'] += count
            if count:
                if root:
                    ends['reentry' if productive and expected == start else 'other_native'] += 1
                root = service = probe = None
            # Even a productive generated prefix may end in a refusal.
            if count or why == 'refused':
                exit_pc, reason = target, why
        elif event == 'P':
            pc, lookup = args
            require(lookup in ('ordinary', 'bridge', 'missing'), 'invalid lookup')
            probe = uint(pc)
            totals['requests'] += 1
            totals['probes'] += lookup == 'missing'
            require((lookup == 'ordinary') == (probe in lengths), 'wrong static inventory')
        elif event == 'C':
            *numbers, outcome = args
            pc, target, count, retry, budget = map(uint, numbers)
            require(0 <= count <= budget and outcome in ('retired', 'memory', 'vector', 'guard', 'other')
                    and bool(count) == (outcome == 'retired'), 'invalid outcome')
            outcomes[outcome] += 1
            location = classify(pc)
            locations[location] += 1
            require(retry <= 1 and (probe is None or probe == pc), 'invalid checked step')
            if retry:
                require(probe is None and root and expected == pc, 'orphan retry')
                totals['retries'] += 1
            if root and expected != pc:
                ends['discontinuity'] += 1
                root = None
            first_call = root is None
            if first_call:
                kind = lookup if probe is not None else 'adapter'
                # A direct tail can exhaust the budget for the next block.
                # Match the *target* guard, not the length of the prefix.
                if kind == 'ordinary' and budget < lengths[pc]:
                    cause = 'short_budget'
                    short['after_prefix' if exit_pc == pc and reason == 'boundary'
                          else 'other'] += 1
                    if service:
                        short['service_overlap'] += 1
                elif service:
                    cause = service
                elif exit_pc == pc and reason == 'refused':
                    cause = 'refused'
                elif kind in ('ordinary', 'bridge'):
                    cause = 'zero_native'
                else:
                    cause = 'missing' if kind == 'missing' else 'other'
                via = reason if exit_pc == pc and reason else 'external'
                root = '/'.join((cause, location, kind, via))
                first_sites.add(pc)
                renewed = False
                initial = pc
                productive = False
                origins[root, 'runs'] += 1
            phase = 'retry' if retry else 'initial' if first_call else 'following'
            steps[phase] += 1
            if count and not productive:
                origins[root, 'productive_runs'] += 1
            origins[root, 'calls'] += 1
            origins[root, 'retired'] += count
            origins[root, 'empty'] += not count
            origins[root, 'retries'] += retry
            if cause == 'short_budget':
                if not first_call and budget > previous_budget:
                    renewed = True
                short['after_renewal'] += renewed
                short['calls'] += 1
                short['retired'] += count
                short['missing_probes'] += probe is not None and lookup == 'missing'
                short['interior_calls'] += location == 'interior'
            if sites is not None:
                sites[initial, root, pc, count, phase, outcome, min(budget, 64)] += 1
            previous_budget = budget
            totals['calls'] += 1
            totals['retired'] += count
            productive |= bool(count)
            expected = target if count else pc
            service = reason = probe = None
        else:
            raise ValueError('unknown audit event')
    require(seq == last and all(len(r) == last for r in rows.values()), 'incomplete audit')
    if root:
        ends['window_end'] += 1
    drain_calls = validate_drain(drain, stats, rows['FEX_FRAME'][-1])
    aggregate = reconcile(rows, frames, first)
    groups = {}
    for (key, metric), value in origins.items():
        groups.setdefault(key, {})[metric] = value
    ranked = sorted(groups.items(), key=lambda pair: -pair[1]['calls'])
    return dict(first=first, last=last, returns=last-first+1, totals=aggregate, steps=steps,
                first_sites=len(first_sites), drain_calls=drain_calls, short_budget=short, ends=ends, outcomes=outcomes,
                locations=locations, origins=dict(ranked))


def reconcile(rows, frames, first):
    aggregate = Counter()
    for i, entries, calls, charges, retired, _ in dispatches(rows):
        if i < first:
            continue

        def delta(tag, column):
            return rows[tag][i-1][column] - rows[tag][i-2][column]

        requests = delta('ARM_OWNER', 3)
        observed = frames[i]
        require((observed['entries'], observed['calls'], observed['charges'], observed['retired'],
                 observed['requests'], observed['scoped']) ==
                (entries, calls, charges, retired, requests, delta('ARM_SCOPED_RET', 1)),
                f'counter mismatch at return {i}')
        # Adapter probes may bypass the owner. Pure owner slices have
        # exactly one initial call per request and one probe per N or miss.
        if not delta('ARM_OWNER', 2):
            require(requests + observed['retries'] == calls and
                    observed['probes'] == delta('ARM_NATIVE', 1), f'owner mismatch at return {i}')
        observed['reference_calls'] = delta('FEX_FRAME', 19)
        require(observed['reference_calls'] >= 0, 'reference counter regression')
        aggregate.update(observed)
    return aggregate


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('log', type=Path)
    cli.add_argument('inventory', type=Path)
    cli.add_argument('--first', type=int, required=True)
    cli.add_argument('--last', type=int, required=True)
    cli.add_argument('--ranked', action='store_true',
                     help='use capped timing rankings instead of ARM_AUDIT events (allows --first 1)')
    args = cli.parse_args()
    try:
        with args.log.open() as lines:
            reduce_log = ranked if args.ranked else analyze
            result = reduce_log(lines, json.loads(args.inventory.read_bytes()), args.first, args.last)
    except (OSError, ValueError, KeyError, TypeError):
        cli.error('inconsistent or incomplete private audit inputs')
    print(json.dumps(result, indent=2))


if __name__ == '__main__':
    main()
