"""Reconcile checked compiler starts and call misses without exposing guest locations."""
import argparse
import json
from pathlib import Path
import re

from arm_checked_forms import MILESTONES, require

TRIGGERS = ('first', 'later', 'retry', 'unknown')
STARTS = ('first', 'after_clear', 'same', 'unresolved')
LABELS = ('family', 'bits', 'addressing', 'start', 'trigger', 'relation')
FIELDS = ('blocks', 'compile_ns', 'bytes')


def checked_compiles(lines):
    forms, visits, rebuild, totals, calls = {}, {}, {}, {}, {}
    retries = dict.fromkeys(MILESTONES, 0)
    for line in lines:
        if not line.startswith(('ARM_CHECKED_', 'FEX_COMPILE ', 'FEX_FRAME ')):
            continue
        tag, *row = line.split()
        if tag == 'ARM_CHECKED_REBUILD':
            counters = dict(item.split('=') for item in row)
            frame = int(counters.pop('frame'))
            if frame in MILESTONES:
                require(frame not in rebuild, 'duplicate rebuild snapshot')
                rebuild[frame] = {k: int(v) for k, v in counters.items()}
            continue
        if tag not in ('FEX_COMPILE', 'FEX_FRAME', 'ARM_CHECKED_FORM',
                       'ARM_CHECKED_COMPILE', 'ARM_CHECKED_VISIT'):
            continue
        frame = int(row[0])
        if frame not in MILESTONES:
            continue
        if tag == 'FEX_COMPILE':
            require(frame not in totals and len(row) == 5, 'invalid compiler snapshot')
            totals[frame] = tuple(map(int, row[1:4]))
        elif tag == 'FEX_FRAME':
            require(frame not in calls and len(row) >= 12, 'invalid dispatch snapshot')
            calls[frame] = int(row[3]), int(row[3])-int(row[11])
        elif tag == 'ARM_CHECKED_FORM':
            retries[frame] += int(row[8])
        elif tag == 'ARM_CHECKED_VISIT':
            _, trigger, n, misses = row
            table = visits.setdefault(frame, {})
            require(trigger in TRIGGERS and trigger not in table, 'invalid or duplicate visit')
            table[trigger] = int(n), int(misses)
        else:
            _, name, bits, addr, start, trigger, relation, n, ns, size = row
            key = (name, int(bits), addr, start, trigger, relation)
            table = forms.setdefault(frame, {})
            require(key not in table and start in STARTS and trigger in TRIGGERS and
                    relation in ('entry', 'successor', 'unknown') and
                    all(re.fullmatch('[a-z][a-z0-9_]*', s) for s in (name, addr)),
                    'invalid or duplicate compiler label')
            table[key] = int(n), int(ns), int(size)

    require(1 in totals and totals.keys() == calls.keys() == visits.keys() == rebuild.keys()
            and forms.keys() <= totals.keys(), 'missing compiler boundary')
    for frame, total in totals.items():
        table = forms.setdefault(frame, {})
        require(tuple(map(sum, zip(*table.values()))) == total if table else not any(total),
                'compiler count, time or byte mismatch')
        for kind in STARTS:
            costs = [v for k, v in table.items() if k[3] == kind]
            require((sum(v[0] for v in costs), sum(v[1] for v in costs)) ==
                    (rebuild[frame][kind], rebuild[frame][kind+'_ns']), 'compiler generation mismatch')
        require(visits[frame].keys() == set(TRIGGERS) and
                tuple(map(sum, zip(*visits[frame].values()))) == calls[frame] and
                visits[frame]['retry'][0] == retries[frame], 'dispatch or retry mismatch')

    def delta(table, end, start):
        before = table.get(start, {})
        require(before.keys() <= table[end].keys(), 'missing cumulative key')
        for key, values in table[end].items():
            diff = tuple(b-a for a, b in zip(before.get(key, (0,)*len(values)), values))
            require(min(diff) >= 0, 'decreasing compiler counter')
            yield key, diff

    def window(end, start=0):
        result = {}
        for name, (n, misses) in delta(visits, end, start):
            require(n >= misses, 'more misses than calls')
            result[name] = dict(calls=n, misses=misses)
        rows = [dict(zip(LABELS+FIELDS, key+v)) for key, v in delta(forms, end, start) if any(v)]
        rows.sort(key=lambda r: (-r['compile_ns'], -r['blocks'], r['family']))
        return dict(first=start+1, last=end, visits=result, forms=rows,
                    **{k: sum(row[k] for row in rows) for k in FIELDS})

    report = {'startup': window(1)}
    if 1821 in totals:
        window(1821, 1)
    if 1940 in totals:
        require(1821 in totals, 'missing pre-gameplay boundary')
        report.update(gameplay=window(1940, 1821), through_1940=window(1940))
    return report


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log', type=Path)
    with parser.parse_args().log.open() as src:
        print(json.dumps(checked_compiles(src), indent=2))
