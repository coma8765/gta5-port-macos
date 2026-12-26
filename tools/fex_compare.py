"""Compare scored FEX replay directories against one Unicorn control, without title data."""
import argparse
import csv
import json
from pathlib import Path
import statistics

import fex_bench as bench
from ssh_bench import digest, require


def read(path):
    return json.loads(path.read_text())


def identity(run):
    require((run / 'exit.txt').read_text().strip() == '0', 'failed launch')
    frames = bench.frames(run / 'stderr.log')
    keys = bench.FRAME_KEYS + ('queue', 'terminal_draws', 'inline_draws', 'zero_draws',
                              'flip_offset', 'frame_lag', 'cross_frame')
    files = {str(p.relative_to(run)): digest(p) for folder in ('samples', 'observations')
             for p in (run / folder).rglob('*') if p.is_file()}
    require(any(k.startswith('samples/') for k in files), 'missing image samples')
    return (read(run / 'inputs.json'), bench.stable_guest(read(run / 'stdout.log')),
            [tuple(frame[k] for k in keys) for frame in frames], files)


def work(rows, first, last):
    keys = ('charged', 'native', 'services', 'fp_helpers', 'budget', 'runs',
            'fallback_calls', 'fallback_instructions', 'direct_jumps')
    require([int(row['sequence']) for row in rows] == list(range(first, last + 1)),
            'wrong steady window')
    return [tuple(int(row[k]) for k in keys) for row in rows]


def compare(oracle, runs):
    require(len(set(p.resolve() for p in runs)) == len(runs), 'repeated launch')
    control = read(oracle / 'gameplay.json')
    require(control['backend'] == 'unicorn', 'expected scored Unicorn reference')
    first, last = control['first'], control['last']
    expected = identity(oracle)
    baseline = None
    output = []
    for run in runs:
        require(identity(run) == expected, f'replay mismatch in {run.name}')
        reports = [run / name for name in ('gameplay.json', 'counters-only.json', 'invert-shadow.json')
                   if (run / name).is_file()]
        require(len(reports) == 1, 'missing or conflicting scores')
        report = read(reports[0])
        require((report['first'], report['last']) == (first, last), 'score window mismatch')
        with (run / 'frames.csv').open() as stream:
            rows = list(csv.DictReader(stream))
        signature = (read(run / 'context.json')['binary'], work(rows, first, last))
        if baseline is None:
            baseline = signature
        require(signature == baseline, 'FEX binary or guest work changed')
        inv = report.get('inversion')
        mode = inv['mode'] if inv else None
        counters = reports[0].name == 'counters-only.json'
        lines = (run / 'stderr.log').read_text().splitlines()
        require(bench.invert_report(lines, first - 1, last, mode, counters) == inv,
                'inversion score disagrees with log')
        row = dict(run=run.name, mode=mode or 'off', frames=len(rows))
        if inv:
            row.update(exercised=inv['exercised'], charges=inv['charges'], checks=inv['checks'])
        if mode == 'shadow':
            require(reports[0].name == 'invert-shadow.json' and report['timing_eligible'] is False,
                    'scored shadow run')
        else:
            require(report['backend'] == 'fexcore' and counters == bool(report.get('counters_only')),
                    'wrong timing mode')
            row.update(counters_only=counters,
                       cpu_ms=statistics.mean(int(r['unicorn_us']) for r in rows) / 1000,
                       frame_ms=statistics.mean(int(r['frame_ns']) for r in rows) / 1e6)
            if inv and inv['exercised'] and not counters:
                row['region_ms'] = (inv['bridge_ns'] + inv['region_fex_ns']) / len(rows) / 1e6
        output.append(row)
    return output


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('oracle', type=Path)
    parser.add_argument('runs', type=Path, nargs='+')
    args = parser.parse_args()
    print(json.dumps(compare(args.oracle, args.runs), indent=2))
