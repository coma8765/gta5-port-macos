"""Owner-only CI check. Keep private input, binaries and logs on this runner."""
import json
import math
import os
from pathlib import Path
import shutil
import statistics
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import arm_runtime_criteria as criteria
import skip_draw
import ssh_bench as bench

BUILD = ROOT / 'build'
CACHE = BUILD / '.arm-static'
FLIPS = 181
# Same package pin as the original owner workflow in #1132.
PACKAGE = '17d74b91f326a9e84ceb98f1d71020940da658ae3e545663508fb701498cfce3'


def check(ok):
    if not ok:
        raise ValueError('invalid benchmark evidence')


def preparation(log, reuse):
    line, = [s for s in log.splitlines() if s.startswith('ARM_PREBUILD ')]
    data = json.loads(line.partition(' ')[2])
    check(data['cache_hit'] is reuse)
    stages = ('emit_ms', 'compile_ms', 'link_ms', 'sign_ms')
    result = {k: data[k] for k in ('total_ms', 'extract_ms', *stages)}
    check(all(type(t) in (int, float) and math.isfinite(t) and t >= 0 for t in result.values()))
    check(result['total_ms'] >= result['extract_ms'] + sum(result[k] for k in stages) > 0)
    check(result['extract_ms'] > 0)
    check(all((result[k] == 0) == reuse for k in stages))
    return dict(cache_hit=reuse, **result)


def metrics(values, limit):
    check(all(math.isfinite(v) and v > 0 for v in values))
    return dict(total=sum(values), mean=statistics.mean(values), median=statistics.median(values),
                worst_flip=values.index(max(values)) + 2,
                p95=sorted(values)[math.ceil(.95 * len(values)) - 1], maximum=max(values),
                limit_ms=limit, over_limit=sum(v > limit for v in values))


def analyze(info, lines, flips, diagnostic):
    check(skip_draw.completed(info, flips) and info['source_unchanged'] is True)
    check(lines.count('CPU_BACKEND native-arm64') == lines.count('ARM_STATIC_OWNER admitted=1') == 1)
    check(not any(s.startswith('ARM_OFFLINE ') for s in lines))
    intervals = skip_draw.intervals('\n'.join(lines), flips)
    rows, marks = criteria.parse(lines, flips)
    frames = list(criteria.dispatches(rows))
    window = criteria.share(frames[1:])
    arm = rows['ARM_NATIVE']
    check(arm[0][5] > 0 and not arm[-1][6] and arm[-1][4] > arm[0][4])
    check(marks['ARM_WARM']['regions'] == 0 and window['generated_charges'] > 0)
    first = next(record for record in (json.loads(s.partition(' ')[2]) for s in lines
                 if s.startswith('SCOPED_CPU ')) if record['kind'] == 'skipped')
    check(0 < first['engine_ns'] <= first['elapsed_ns'])
    report = dict(first_engine_ms=first['engine_ns']/1e6, first_session_ms=first['elapsed_ns']/1e6,
                  guest_engine_ms=metrics([r[1] for r in intervals], 10),
                  elapsed_ms=metrics([r[2] for r in intervals], 16),
                  first_flip_dispatch=criteria.share(frames[:1]), interval_dispatch=window,
                  total_dispatch=criteria.share(frames),
                  interval_image_validations=arm[-1][5] - arm[0][5],
                  interval_blocks=arm[-1][4] - arm[0][4],
                  runtime_compile=criteria.compile_cost(rows['FEX_COMPILE'], marks['ARM_WARM']))
    if diagnostic:
        check(len(rows['ARM_OWNER']) == flips)
        report['owner_total'] = criteria.ownership(rows, frames)
        check(rows['ARM_OWNER'][-1][1] > rows['ARM_OWNER'][0][1])
        regions = [tuple(map(criteria.uint, s.split()[1:])) for s in lines if s.startswith('ARM_REGIONS ')]
        previous = (0, 0, 0)
        for (seq, *current), frame in zip(regions, frames, strict=True):
            runs, blocks, charges = (x-y for x, y in zip(current, previous, strict=True))
            check(seq == frame[0] and 0 <= runs <= blocks <= charges <= frame[3])
            previous = current
        report['interval_region_charges'] = regions[-1][3] - regions[0][3]
    return report


def run(image, env, lease, previous=None):
    # Use the same flags and frame boundary for both sessions. The second
    # adds detailed counters, so its elapsed time is diagnostic only.
    reuse = previous is not None
    env = dict(env, PS5_EXPERIMENT_ARM_STATIC='1', PS5_FEX_TIMING=str(int(reuse)))
    start = time.monotonic_ns()
    built = subprocess.run([sys.executable, '-B', ROOT/'tools/arm_prebuild.py',
                            '--build-dir', BUILD, '--source', image], capture_output=True,
                           text=True, env=env, timeout=900, check=True)
    prepared = preparation(built.stderr, reuse)
    worker = Path(built.stdout.strip()).resolve(strict=True)
    check(worker.parent.parent == CACHE and worker.name == 'ps5_live')
    check(not reuse or previous == worker)
    # The helper verifies signatures before both publication and cache reuse.
    # Observe the first completed flip directly to include worker launch,
    # qualification and image preparation without adding overlapping timers.
    lines = []
    first_ms = None
    with tempfile.TemporaryFile() as out, subprocess.Popen(
            skip_draw.command(worker, image, FLIPS), env=env, pass_fds=(lease.fileno(),),
            stdout=out, stderr=subprocess.PIPE, text=True, errors='replace') as proc:
        timeout = threading.Timer(1950, proc.kill)
        timeout.start()
        try:
            for line in proc.stderr:
                if line.startswith('CPU_BACKEND '):
                    # Ignore any diagnostics from qualification subprocesses.
                    lines.clear()
                    first_ms = None
                if line.startswith(('CPU_BACKEND ', 'ARM_STATIC_OWNER ', 'ARM_WARM ', 'SCOPED_CPU ',
                                    'ARM_NATIVE ', 'ARM_OWNER ', 'ARM_REGIONS ', 'ARM_OFFLINE ', 'FEX_FRAME ', 'FEX_COMPILE ')):
                    lines.append(line.rstrip())
                if first_ms is None and line.startswith('SCOPED_CPU '):
                    if json.loads(line.partition(' ')[2])['kind'] == 'skipped':
                        first_ms = (time.monotonic_ns() - start) / 1e6
            check(proc.wait() == 0 and first_ms is not None)
        finally:
            timeout.cancel()
            if proc.poll() is None:
                proc.kill()
        out.seek(0)
        report = analyze(json.load(out), lines, FLIPS, reuse)
    # These are disjoint. The second is the runtime's own startup compile
    # counter including hint preparation, independent of qualification time.
    initial = prepared['total_ms'] + report['runtime_compile']['initial_ns']/1e6
    return worker, dict(prebuild=prepared, selection_to_first_flip_ms=first_ms,
                        initial_preparation_ms=initial, initial_under_70ms=initial < 70, **report)


class DirectOnly(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, *args):
        return None


def main():
    os.umask(0o077)
    stage = 'private input'
    try:
        # Never put the signed URL on a command line or pass it to children.
        url = os.environ.pop('AW_TEMPORARY_URL', '')
        check(url.startswith('https://'))
        env = {k: os.environ[k] for k in ('HOME', 'PATH', 'USER', 'LOGNAME', 'TMPDIR', 'LANG',
               'LC_ALL', 'DEVELOPER_DIR', 'PYTHONPATH', 'SDKROOT') if k in os.environ}
        with tempfile.TemporaryDirectory(dir=os.environ['RUNNER_TEMP']) as directory:
            image = Path(directory) / 'input.ffpfsc'
            with urllib.request.build_opener(DirectOnly).open(url, timeout=180) as response:
                with image.open('xb') as output:
                    shutil.copyfileobj(response, output)
            check(bench.digest(image) == PACKAGE)
            stage = 'fresh cache'
            CACHE.mkdir(mode=0o700)
            try:
                with bench.host_lock() as lease:
                    stage = 'cold selection or execution'
                    worker, cold = run(image, env, lease)
                    stage = 'cached selection or owner diagnostics'
                    _, warm = run(image, env, lease, worker)
            finally:
                shutil.rmtree(CACHE)
        stage = 'aggregate summary'
        evidence = json.dumps(dict(cold=cold, cached_diagnostic=warm), allow_nan=False, indent=2)
        summary = ('### Static ARM64, 180 unrendered intervals\n'
                   'Startup ends at skipped flip 1. Guest engine time is nested in elapsed time. '
                   'Cached timing includes detailed diagnostics. Runtime compilation excludes prebuild. '
                   'Gameplay, GPU work and presented frames are outside this check.\n\n'
                   '```json\n' + evidence + '\n```\n')
        with open(os.environ['GITHUB_STEP_SUMMARY'], 'a') as out:
            out.write(summary)
        print(summary)
        return 0
    except Exception:
        # Raw command arguments, exceptions and output can all be private.
        print('Static ARM64 check failed during ' + stage, file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
