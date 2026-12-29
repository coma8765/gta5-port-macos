"""Reconcile private C8 ledgers and emit address-free, normalized costs."""
import argparse
import json
from pathlib import Path
import re

MILESTONES = (1, 1821, 1940)
FIELDS = ('calls', 'retired', 'elapsed_ns', 'retries', 'after_invalidation')


def require(condition, why):
    if not condition:
        raise ValueError(why)


def checked_forms(lines):
    groups = {i: {} for i in MILESTONES}
    totals, owners, retired, fex = {}, {}, {}, {}
    for line in lines:
        if not line.startswith(('ARM_CHECKED_', 'ARM_COLD ', 'FEX_FRAME ')):
            continue
        key, *row = line.split()
        if key == 'ARM_COLD':
            fields = dict(v.split('=') for v in row)
            i = int(fields['frame'])
            if i in groups:
                require(i not in owners, 'duplicate owner frame')
                owners[i] = int(fields['checked'])
        elif key in ('FEX_FRAME', 'ARM_CHECKED_CHARGES'):
            require(len(row) >= (18 if key == 'FEX_FRAME' else 2), 'short checked frame')
            i = int(row[0])
            table = fex if key == 'FEX_FRAME' else retired
            if i in groups:
                require(i not in table, 'duplicate checked frame')
                table[i] = (int(row[3]), int(row[17])) if table is fex else int(row[1])
        elif key == 'ARM_CHECKED_TOTAL':
            i, calls, charges, ns, timed = map(int, row)
            require(i in groups and i not in totals and timed in (0, 1), 'invalid site ledger')
            totals[i] = (calls, charges, ns, timed)
        elif key == 'ARM_CHECKED_FORM':
            frame, name, bits, address, reason, *counts = row
            i = int(frame)
            require(i in groups and all(re.fullmatch('[a-z][a-z0-9_]*', s)
                                        for s in (name, address, reason)), 'invalid form label')
            form = (name, int(bits), address, reason)
            values = tuple(map(int, counts))
            require(form not in groups[i] and len(values) == len(FIELDS) and min(values) >= 0 and
                    values[0] >= max(values[3:]), 'invalid or duplicate form')
            groups[i][form] = values
    require(1 in totals and totals.keys() == owners.keys() == retired.keys() == fex.keys(),
            'missing form boundary')
    require(all(i in totals or not rows for i, rows in groups.items()), 'unmatched forms')
    require(len({v[3] for v in totals.values()}) == 1, 'changed timing mode')
    for i, (calls, charges, ns, timed) in totals.items():
        rows = groups[i].values()
        require(sum(r[0] for r in rows) == calls == owners[i] == fex[i][0] and
                sum(r[1] for r in rows) == charges == retired[i], 'checked count mismatch')
        # Each cumulative class converts its own integer Mach ticks once.
        require(ns == fex[i][1] and 0 <= ns - sum(r[2] for r in rows) < max(1, len(rows)) and
                (timed or not ns), 'checked clock mismatch')

    def window(end, start=0):
        earlier = groups.get(start, {})
        require(earlier.keys() <= groups[end].keys(), 'disappearing form')
        ranked = []
        for form, values in groups[end].items():
            delta = tuple(b-a for a, b in zip(earlier.get(form, (0,)*len(FIELDS)), values))
            require(min(delta) >= 0 and delta[0] >= max(delta[3:]), 'decreasing form ledger')
            if delta[0]:
                row = dict(zip(('family', 'bits', 'addressing', 'reason'), form))
                ranked.append(dict(row, **dict(zip(FIELDS, delta))))
        before = totals.get(start, (0, 0, 0))
        result = {key: totals[end][j] - before[j] for j, key in enumerate(FIELDS[:3])}
        ranked.sort(key=lambda r: (-r['elapsed_ns'], -r['calls'], r['family']))
        return dict(result, first=start+1, last=end, timed=bool(totals[end][3]), forms=ranked)

    result = {'startup': window(1)}
    if 1821 in totals:
        window(1821, 1)  # Reconcile even the unranked middle interval.
    if 1940 in totals:
        require(1821 in totals, 'missing pre-gameplay boundary')
        result.update(gameplay=window(1940, 1821), through_1940=window(1940))
    return result


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log', type=Path)
    args = parser.parse_args()
    with args.log.open() as log:
        print(json.dumps(checked_forms(log), indent=2))
