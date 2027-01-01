"""Render job timing, step links, measured frames and source coverage."""
from datetime import datetime, timezone
import json
import math
import os
from pathlib import Path
import re
import statistics
import subprocess

MARK = '<!-- macos-ci-report -->'


def stamp(value):
    return datetime.fromisoformat(value.replace('Z', '+00:00')) if value else None


def seconds(start, end):
    if not start or not end or end < start:
        return None
    return int((end - start).total_seconds())


def timing(job, now):
    created = stamp(job.get('created_at'))
    start = stamp(job.get('started_at')) if job.get('runner_name') else None
    end = stamp(job.get('completed_at'))
    if job.get('conclusion') == 'skipped' or (start and created and start < created):
        return None, None
    return seconds(created, start or end or now), seconds(start, end or now)


def duration(n):
    return '—' if n is None else f'{n//60}m {n%60:02d}s' if n >= 60 else f'{n}s'


def clean(s):
    return re.sub(r'[^a-zA-Z0-9 _,.:/+()=-]', '?', str(s))[:110]


def delta(value, base, suffix=''):
    return '—' if value is None or base is None else f'{value-base:+.2f}{suffix}'


def jobs_table(jobs, baseline, now):
    refs = {j['name']: j for j in baseline if j['conclusion'] == 'success'}
    failures = []
    table = ['| Job · logs | State | Runner wait | Execution | Δ wait | Δ execution |',
             '|---|---|---:|---:|---:|---:|']
    for j in jobs:
        name = j['name']
        status = j['conclusion'] or j['status']
        wait, elapsed = timing(j, now)
        other = refs.get(name)
        before = (None, None)
        if other and other['labels'] == j['labels'] and j['conclusion'] == 'success':
            before = timing(other, now)
        link = j['html_url']
        title = clean(name)
        table.append(f'| [{title}]({link}) | {status} | {duration(wait)} | {duration(elapsed)} | '
                     f'{delta(wait, before[0], "s")} | {delta(elapsed, before[1], "s")} |')
        if status in ('failure', 'cancelled', 'timed_out', 'action_required'):
            failed = [s for s in j.get('steps', []) if s['conclusion'] in ('failure', 'cancelled', 'timed_out')]
            for step in failed:
                failures.append(f"- **{title}** · [{clean(step['name'])}]({link}#step:{step['number']}:1) · {status}")
            if not failed:
                failures.append(f'- [{title}]({link}) · {status} · no failed step recorded')
    return table, failures


def frames_table(head, base):
    result = ['### Animal Well · M1 Pro · offscreen Metal · frames 963–980']
    for rows in (head, base):
        if rows and (len(rows) != 18 or any(len(row) != 4 or row[0] != i or
                not all(type(v) is int and 0 < v < 60_000_000 for v in row)
                for i, row in enumerate(rows, 963))):
            raise ValueError('Invalid frame window')
    if not head and not base:
        return result + ['No validated frame sample yet.']
    result += ['CPU runtime is engine time. CPU full includes guest services. These elapsed intervals can overlap GPU work. All values are ms per frame.',
               '', '| Metric | Master median | PR median | Δ | Master p95 | PR p95 | Δ |',
               '|---|---:|---:|---:|---:|---:|---:|']
    def fmt(n):
        return '—' if n is None else f'{n:.3f}'
    def stats(rows, k):
        if not rows:
            return None, None
        values = sorted(r[k]/1000 for r in rows)
        return statistics.median(values), values[math.ceil(len(values)*.95)-1]
    for k, label in enumerate(('CPU runtime', 'CPU full', 'GPU'), 1):
        m, p = stats(base, k)
        n, q = stats(head, k)
        result.append(f'| {label} | {fmt(m)} | {fmt(n)} | {delta(n,m)} | {fmt(p)} | {fmt(q)} | {delta(q,p)} |')
    if head:
        result += ['', '<details><summary>Individual frames · PR and change from master (ms)</summary>', '',
                   '| Frame | CPU runtime | Δ | CPU full | Δ | GPU | Δ |', '|---:|---:|---:|---:|---:|---:|---:|']
        for i, row in enumerate(head):
            cells = [str(row[0])]
            for k in (1,2,3):
                cells.extend([fmt(row[k]/1000), delta(row[k]/1000, base[i][k]/1000 if base else None)])
            result.append('| ' + ' | '.join(cells) + ' |')
        result.extend(['', '</details>'])
    return result


def coverage_table(head, base):
    def ratio(data, a='covered', b='total'):
        return 100 * data[a] / data[b] if data and data[b] else None
    def label(data, a='covered', b='total'):
        value = ratio(data, a, b)
        if value is None:
            return 'No mapped changed lines' if data and b == 'changed' else 'Pending or unavailable'
        return f'{data[a]}/{data[b]} ({value:.2f}%)'
    lines = ['### C++ and Objective-C++ line coverage',
             '| Master | PR | Δ percentage points | Changed lines hit |', '|---:|---:|---:|---:|',
             f'| {label(base)} | {label(head)} | {delta(ratio(head),ratio(base))} | {label(head,"tested","changed")} |',
             'LLVM-mapped lines in src, include, apps and experiments. Changed coverage counts executable lines added or modified against the pinned master tree.']
    for name, data in [('Master', base), ('PR', head)]:
        if data and data.get('mismatch'):
            lines.append(f'{name} · LLVM reported mismatched function profiles. Counts are approximate. See llvm.log.')
        if data and data.get('native_excluded'):
            lines.append(f"{name} · {data['native_excluded']} native-only tests unavailable for instrumentation on this VM.")
        if data and data['ctest']:
            lines.append(f'**{name} coverage is partial.** Instrumented CTest returned {int(data["ctest"])}.')
    return lines


def api(path, payload=None):
    command = ['gh', 'api', 'repos/' + os.environ['GITHUB_REPOSITORY'] + path]
    if payload is not None:
        command += ['--input', '-']
    return json.loads(subprocess.check_output(command, input=json.dumps(payload).encode() if payload else None))


def render(jobs, baseline, env, now):
    def read(key):
        return json.loads(env[key]) if env.get(key) else None

    table, failures = jobs_table(jobs, baseline, now)
    header = [MARK, f"## macOS CI · [run {env['GITHUB_RUN_ID']}]({env['RUN_URL']})",
              f"PR `{env['HEAD_SHA'][:12]}` · master `{env['BASE_SHA'][:12]}` · {now:%Y-%m-%d %H:%M UTC}", '']
    if failures:
        header.extend(['### Failed or cancelled steps', *failures, ''])
    for key, platform in [('PHYSICAL_TESTS', 'M1 JIT and audio'), ('TESTS', 'Hosted')]:
        tests = read(key)
        if not tests:
            continue
        passed = tests['total'] - tests['failed'] - tests['skipped']
        header.append(f"**{platform} CTest** · {passed} passed · {tests['failed']} failed · {tests['skipped']} skipped · {tests['total']} selected")
        if tests.get('slow'):
            header.append('Slowest · ' + ' · '.join(f"`{clean(n)}` {t:.2f}s" for t,n in tests['slow']))
        if tests['jit']:
            header.append('The runner reported `jit_write_protection_unsupported`.')
        if tests['names']:
            header.extend(['', '<details><summary>Failed tests (first 50)</summary>', '',
                           *['- `' + clean(n) + '`' for n in tests['names']], '', '</details>'])
    for key, label in [('TEST_LOGS', 'CTest output and JUnit'), ('COV_LOGS', 'Coverage, missed lines and test logs')]:
        url = env.get(key)
        if url and re.fullmatch(r'https://github.com/[\w./-]+', url):
            header.append(f'[{label}]({url})')
    note = 'Job deltas use successful master jobs with matching names and runner labels.' if baseline else 'No matching master job history for this revision.'
    if env.get('FRAMES') or env.get('BASE_FRAMES'):
        header.extend(['', *frames_table(read('FRAMES'), read('BASE_FRAMES'))])
    return '\n'.join([*header, '',
                     *coverage_table(read('COVERAGE'), read('BASE_COVERAGE')), '',
                     '### Queue and execution', *table, '',
                     'Wait starts when GitHub creates the job, after dependencies. Active jobs show elapsed time. '
                     'A dash indicates unavailable or incomparable data. ' + note])


def main():
    env = dict(os.environ)
    run = env['GITHUB_RUN_ID']
    pr = json.loads(Path(env['GITHUB_EVENT_PATH']).read_text())['pull_request']
    env.update(HEAD_SHA=pr['head']['sha'], BASE_SHA=pr['base']['sha'],
               RUN_URL=f"https://github.com/{env['GITHUB_REPOSITORY']}/actions/runs/{run}")
    jobs = api(f'/actions/runs/{run}/jobs?per_page=100')['jobs']
    runs = api('/actions/workflows/macos.yml/runs?event=push&branch=master&head_sha=' + env['BASE_SHA'])
    match = next((r for r in runs['workflow_runs'] if r['head_sha'] == env['BASE_SHA']
                  and r['status'] == 'completed' and r['conclusion'] != 'cancelled'), None)
    baseline = api(f"/actions/runs/{match['id']}/jobs?per_page=100")['jobs'] if match else []
    body = render(jobs, baseline, env, datetime.now(timezone.utc))
    Path(env['GITHUB_STEP_SUMMARY']).write_text(body)
    print(body)
    if env.get('POST_REPORT') != 'true':
        return
    number = pr['number']
    current = api(f'/pulls/{number}')
    if current['head']['sha'] != env['HEAD_SHA'] or current['state'] != 'open':
        return
    path = f'/issues/{number}/comments'
    old = api(path + '?per_page=100')
    api(path, {'body': body})
    for comment in old:
        if comment['user']['login'] == 'github-actions[bot]' and comment['body'].startswith(MARK):
            previous = '<details><summary>Earlier macOS report</summary>\n\n' + comment['body'] + '\n\n</details>'
            subprocess.run(['gh', 'api', '--silent', '-X', 'PATCH',
                            f"repos/{env['GITHUB_REPOSITORY']}/issues/comments/{comment['id']}",
                            '--input', '-'], input=json.dumps(dict(body=previous)).encode(), check=True)


if __name__ == '__main__':
    main()
