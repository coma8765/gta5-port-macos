"""Reconcile diagnostic ARM memory rows and emit aggregate JSON for an inclusive window.

    python3 tools/arm_inventory.py stderr.log --first 1822 --last 1940

Include the preceding frame for cumulative deltas. The four ARM_ACCESS rows
alone form the denominator. Nested queries, graph counts and admitted spans
are reported separately. Check route and output identity independently.
"""
import argparse
from collections import Counter, defaultdict
import json
from pathlib import Path

from arm_runtime_criteria import Invalid, require, uint

ACCESS = 'accesses validations refills denials bytes'.split()
KINDS = ('stack', 'fixed', 'affine', 'arbitrary')
DYNAMIC = ('indexed', 'replacing', 'fixed', 'stack', 'object', 'changing', 'first', 'other')
ACTIVITY = 'maps unmaps rollbacks protects fences releases watches write_ranges read_ranges'.split()
FIELDS = {
    'ARM_NATIVE': 'probes entries charges blocks checks rejected retired ns'.split(),
    'ARM_MEMORY': ('charges direct_hits direct_misses stack_hits stack_misses window_hits '
                   'window_misses window_failures stack_window_hits ordinary4 ordinary8 '
                   'ordinary_fills ordinary_failures fills region_searches').split(),
    'ARM_FIXED': 'validations denials accesses bytes'.split(),
    'ARM_PROVEN': 'validations denials accesses bytes'.split(),
    'ARM_STACK_CHECKS': 'sp_single sp_grouped sp_probes bp_single bp_grouped bp_probes'.split(),
    'ARM_CHECK_NS': ['validation_ns', 'invalidation_ns'],
    'ARM_ACCESS': ACCESS,
    'ARM_DYNAMIC': ACCESS,
    'ARM_GRAPH_ACCESS': ['accesses', 'bytes'],
    'ARM_ARENA_ACTIVITY': ACTIVITY,
    'ARM_ARENA_ACCESS': ['validations', 'accesses', 'bytes'],
    'ARM_ARENA_GRAPH': ['accesses', 'bytes'],
}


def parse(lines, first, last):
    rows = defaultdict(dict)
    for line in lines:
        parts = line.split()
        if not parts or parts[0] not in FIELDS:
            continue
        tag = parts[0]
        require(len(parts) >= 2, 'missing frame for ' + tag)
        seq = uint(parts[1])
        if not first <= seq <= last and not (seq == first-1 and tag in ('ARM_NATIVE', 'ARM_ARENA_ACTIVITY')):
            continue
        values = parts[2:]
        fields = FIELDS[tag]
        group = None
        if tag in ('ARM_ACCESS', 'ARM_DYNAMIC', 'ARM_GRAPH_ACCESS', 'ARM_ARENA_ACCESS', 'ARM_ARENA_GRAPH'):
            graph = tag in ('ARM_GRAPH_ACCESS', 'ARM_ARENA_GRAPH')
            require(len(values) == len(fields) + 1 + graph, 'invalid width for ' + tag)
            ordinal = uint(values.pop(0)) if graph else None
            kind = values.pop(0)
            kinds = KINDS if tag == 'ARM_ACCESS' else DYNAMIC
            if tag == 'ARM_ARENA_ACCESS':
                kinds += ('literal',)
            require(ordinal != 0 and kind in kinds,
                    'unknown category for ' + tag)
            group = (ordinal, kind) if graph else kind
        elif tag == 'ARM_ARENA_ACTIVITY':
            require([v.partition('=')[0] for v in values] == fields, 'invalid activity fields')
            values = [v.partition('=')[2] for v in values]
        require(len(values) == len(fields), 'invalid width for ' + tag)
        bucket = rows[seq].setdefault(tag, {}) if group else rows[seq]
        key = group or tag
        require(key not in bucket, f'duplicate {tag} at frame {seq}')
        bucket[key] = Counter(dict(zip(fields, map(uint, values))))
    return rows


def reconcile(frame, seq, previous):
    def check(ok, name):
        require(ok, f'{name} mismatch at frame {seq}')

    optional = {'ARM_ARENA_ACTIVITY', 'ARM_GRAPH_ACCESS', 'ARM_ARENA_ACCESS', 'ARM_ARENA_GRAPH', 'ARM_FIXED'}
    check(FIELDS.keys() - optional <= frame.keys(), 'required rows')
    access, dynamic = frame['ARM_ACCESS'], frame['ARM_DYNAMIC']
    check(access.keys() == set(KINDS) and dynamic.keys() == set(DYNAMIC), 'categories')
    memory, proof = frame['ARM_MEMORY'], frame['ARM_PROVEN']
    pages = frame.get('ARM_FIXED', Counter())
    check(frame['ARM_NATIVE']['charges'] - previous == memory['charges'], 'charges')
    checks = sum(frame['ARM_STACK_CHECKS'].values())
    check(checks == memory['stack_hits'] + memory['stack_misses'] <= access['stack']['validations'],
          'stack checks')
    check(memory['stack_window_hits'] <= min(memory['stack_misses'], memory['window_hits']) and
          memory['window_failures'] <= memory['window_misses'] and
          memory['ordinary_failures'] <= memory['ordinary_fills'] <= memory['ordinary4'] + memory['ordinary8'] + pages['validations']
          and memory['region_searches'] <= memory['fills'], 'nested checks')
    for part in (*access.values(), *dynamic.values(), proof, pages):
        check(part['denials'] <= part['validations'] and part['refills'] <= part['validations']
              and part['accesses'] <= part['bytes'] <= 32 * part['accesses'], 'payload')
    arena = frame.get('ARM_ARENA_ACCESS', {})
    if arena:
        check(arena.keys() == set(DYNAMIC) | {'literal'}, 'arena categories')
    for kind, part in arena.items():
        outer = access['fixed'] - pages if kind == 'literal' else dynamic[kind]
        check(part <= outer and part['accesses'] <= part['validations'] and
              part['accesses'] <= part['bytes'] <= 32 * part['accesses'], 'arena subset')
    # Arena literals and fixed page grants are disjoint subsets of fixed.
    ranged_hits = memory['direct_hits'] - pages['accesses'] - sum(row['accesses'] for row in arena.values())
    check(proof <= access['affine'] and pages <= access['fixed'] and
          pages['validations'] - pages['denials'] <= pages['accesses'] and
          proof['accesses'] <= ranged_hits <= access['stack']['accesses'] + access['affine']['accesses'],
          'direct and proven subsets')
    for part in (*dynamic.values(), access['fixed'] - pages):
        check(part['accesses'] + part['denials'] == part['validations'], 'single checks')
    check(sum(dynamic.values(), Counter()) == access['arbitrary'], 'dynamic partition')
    graph_sums = defaultdict(Counter)
    for (_, kind), part in frame.get('ARM_GRAPH_ACCESS', {}).items():
        check(0 < part['accesses'] <= part['bytes'] <= 32 * part['accesses'], 'graph payload')
        graph_sums[kind].update(part)
    check(all(part <= dynamic[kind] for kind, part in graph_sums.items()), 'graph subsets')
    granted = defaultdict(Counter)
    for key, part in frame.get('ARM_ARENA_GRAPH', {}).items():
        check(part <= frame.get('ARM_GRAPH_ACCESS', {}).get(key, Counter()) and
              0 < part['accesses'] <= part['bytes'] <= 32 * part['accesses'], 'arena graph')
        granted[key[1]].update(part)
    check(all(part <= arena.get(kind, Counter()) for kind, part in granted.items()), 'arena graph subset')
    # A scalar service can call the mapping lookup outside an outer native query.
    check(sum(part['refills'] for part in access.values()) <= memory['fills'], 'fills')


def summarize(lines, first=1822, last=1940):
    require(1 <= first <= last, 'invalid frame range')
    rows = parse(lines, first, last)
    require(first == 1 or 'ARM_NATIVE' in rows[first-1], 'missing preceding ARM_NATIVE')
    fixed = any('ARM_FIXED' in f for f in rows.values())
    arena = any('ARM_ARENA_ACCESS' in f for f in rows.values())
    activity = any('ARM_ARENA_ACTIVITY' in f for f in rows.values())
    require(not activity or first == 1 or 'ARM_ARENA_ACTIVITY' in rows[first-1], 'missing preceding activity')
    totals = dict(first=first, last=last, frames=last-first+1, total=Counter(), access=defaultdict(Counter),
                  dynamic=defaultdict(Counter), graphs={}, activity=Counter())
    previous = rows[first-1].get('ARM_NATIVE', Counter())['charges']
    before = rows[first-1].get('ARM_ARENA_ACTIVITY', Counter())
    for seq in range(first, last+1):
        frame = rows[seq]
        reconcile(frame, seq, previous)
        previous = frame['ARM_NATIVE']['charges']
        if fixed:
            require('ARM_FIXED' in frame, f'missing fixed counts at frame {seq}')
            totals.setdefault('fixed_pages', Counter()).update(frame['ARM_FIXED'])
        if arena:
            require('ARM_ARENA_ACCESS' in frame, f'missing arena counts at frame {seq}')
            counts = totals.setdefault('arena', defaultdict(Counter))
            for kind, part in frame['ARM_ARENA_ACCESS'].items():
                counts[kind].update(part)
            for (ordinal, kind), part in frame.get('ARM_ARENA_GRAPH', {}).items():
                totals.setdefault('arena_graphs', {}).setdefault(ordinal, defaultdict(Counter))[kind].update(part)
        if activity:
            current = frame.get('ARM_ARENA_ACTIVITY')
            require(current is not None and current >= before, f'invalid activity at frame {seq}')
            totals['activity'].update(current)
            totals['activity'].subtract(before)
            before = current
        for key, tag in [('memory', 'ARM_MEMORY'), ('timing', 'ARM_CHECK_NS'),
                         ('proven', 'ARM_PROVEN'), ('stack_checks', 'ARM_STACK_CHECKS')]:
            totals.setdefault(key, Counter()).update(frame[tag])
        for key in ('access', 'dynamic'):
            for kind, part in frame['ARM_' + key.upper()].items():
                totals[key][kind].update(part)
                if key == 'access':
                    totals['total'].update(part)
        for (ordinal, kind), part in frame.get('ARM_GRAPH_ACCESS', {}).items():
            totals['graphs'].setdefault(ordinal, defaultdict(Counter))[kind].update(part)
    return totals


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log', type=Path)
    parser.add_argument('--first', type=int, default=1822)
    parser.add_argument('--last', type=int, default=1940)
    args = parser.parse_args()
    try:
        with args.log.open() as stream:
            print(json.dumps(summarize(stream, args.first, args.last), sort_keys=True, indent=2))
    except (OSError, Invalid) as error:
        parser.error(str(error))
