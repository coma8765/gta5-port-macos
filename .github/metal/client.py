"""Download only matching CI artifacts. No checkout or host credentials."""
import datetime
import hashlib
import json
import os
from pathlib import Path
import secrets
import time
import subprocess
import sys
import shutil
import urllib.request

sys.path.insert(0, '/opt/metal')
from artifact import select

env = os.environ
repo = env['GITHUB_REPOSITORY']
event = json.loads(Path(env['GITHUB_EVENT_PATH']).read_text())
pr = event['pull_request']
sha = pr['head']['sha']
label = event['label']['name'] if event['action'] == 'labeled' else ''
mode = {'metal-photo': 'photo', 'metal-video': 'video'}.get(label, 'check')
if len(sys.argv) == 2 and sys.argv[1] in ('frames', 'baseline') and not label:
    mode = sys.argv[1]
run = '/actions/runs/' + env['GITHUB_RUN_ID']
issue = '/issues/' + str(pr['number'])
start = time.monotonic()
expires = int(time.time()) + 265


def api(path, data=None, method=None):
    req = urllib.request.Request('https://api.github.com/repos/' + repo + path,
        data=json.dumps(data).encode() if data else None, method=method,
        headers={'Authorization': 'Bearer ' + env['GH_TOKEN'], 'Content-Type': 'application/json'})
    with urllib.request.urlopen(req, timeout=6) as response:
        return json.loads(response.read() or b'null')


def identify():
    if not label:
        return api(run)
    # Label runs use the most recent macOS workflow run for this exact PR head.
    runs = api('/actions/workflows/macos.yml/runs?event=pull_request&head_sha=' + sha)
    return next(build for build in runs['workflow_runs']
                if any(p['number'] == pr['number'] for p in build['pull_requests']))


def request(lines):
    build = identify()
    path = '/actions/runs/' + str(build['id'])
    lines.append(f"[CI build {build['id']}](https://github.com/{repo}{path})")
    files = []
    if mode != 'baseline':
        items = api(path + '/artifacts')['artifacts']
        files = select(build, items, pr['number'], sha, mode != 'check')
    key = secrets.token_hex(16)
    result = Path('/tmp/' + key)
    directory = Path('/tmp/' + key + '.artifacts')
    try:
        directory.mkdir(mode=0o700)
        for item in files:
            # Reuse only the exact published bytes. The host independently
            # verifies the artifact digest and code signature as usual.
            if mode == 'frames' and item['name'].endswith('.zip'):
                cached = Path(f"/tmp/ps5-checks/{build['id']}-{sha}.zip")
                if cached.is_file() and cached.stat().st_size == item['size_in_bytes']:
                    target = directory / str(item['id'])
                    shutil.copyfile(cached, target)
                    if 'sha256:' + hashlib.sha256(target.read_bytes()).hexdigest() == item['digest']:
                        print('Validated local copy of published CLI')
                        cached.unlink()
                        continue
                    target.unlink()
            url = f"https://api.github.com/repos/{repo}/actions/artifacts/{item['id']}/zip"
            subprocess.run(['curl', '--fail', '--silent', '--location', '--proto', '=https',
                            '--max-time', '115' if item['name'].endswith('.zip') else '20', '--max-filesize', str(item['size_in_bytes']),
                            '-H', '@-', '-o', directory / str(item['id']), url],
                           input=('Authorization: Bearer ' + env['GH_TOKEN']).encode(), check=True)
        result.write_text(f"{key} {mode} {build['id']} {pr['number']} {sha} {expires}")
        result.replace('/tmp/metal-request')
        return wait_for_host(key, result)
    finally:
        shutil.rmtree(directory, ignore_errors=True)


def wait_for_host(key, result):
    while not result.exists():
        if time.monotonic() - start > (65 if mode == 'check' else 273):
            raise TimeoutError
        time.sleep(.05)
    info = json.loads(result.read_text())
    result.unlink()
    return key, info


if mode in ('frames', 'baseline'):
    key, info = request([])
    print(info['message'])
    expected = pr['base']['sha'] if mode == 'baseline' else sha
    if not info['ok'] or info.get('revision') != expected:
        sys.exit('Missing measurement or revision mismatch')
    rows = json.dumps(info['frames'], separators=(',', ':'))
    print('Frame, engine, guest plus services, Metal GPU (microseconds)', rows)
    with open(env['GITHUB_OUTPUT'], 'a') as out:
        print('frames=' + rows, file=out)
    sys.exit(0)


marker = '<!-- ps5-m1-' + mode + ' -->'
lines = [marker, f'### Metal {mode} · Apple M1 Pro · [`{sha[:10]}`](https://github.com/{repo}{run})']
ok = False
try:
    key, info = request(lines)
    # The Linux VM and macOS host clocks can differ by tens of milliseconds.
    overhead = time.monotonic() - start - info['seconds']
    lines.append(f"CI download and bridge overhead {overhead:.2f} s. Host work {info['seconds']:.2f} s.")
    lines.append(info['message'])
    if info.get('file'):
        lines.append(f"Private capture on the Mac at `~/ps5-metal-ci/captures/{key}/{info['file']}`.")
    created = datetime.datetime.fromisoformat(api(run)['created_at'].replace('Z', '+00:00'))
    lines.append(f"Run creation to host start including build and queue {info['start'] - created.timestamp():.1f} s.")
    ok = info['ok']
except (ValueError, StopIteration):
    lines.append('No valid macOS artifact for this PR head. Rerun the macOS build.')
except Exception as exc:
    lines.append('Check incomplete. ' + type(exc).__name__)
lines.insert(2, '**Passed**' if ok else '**Failed**')
body = '\n\n'.join(lines)
print(body)
Path(env['GITHUB_STEP_SUMMARY']).write_text(body)
old = api(issue + '/comments?per_page=100')
api(issue + '/comments', {'body': body})
for comment in old:
    if comment['user']['login'] == 'github-actions[bot]' and comment['body'].startswith(marker):
        api('/issues/comments/' + str(comment['id']),
            {'body': '<details><summary>Earlier Metal ' + mode + '</summary>\n\n' +
             comment['body'] + '\n\n</details>'}, 'PATCH')
if label in ('metal-check', 'metal-photo', 'metal-video'):
    api(issue + '/labels/' + label, method='DELETE')
raise SystemExit(0 if ok else 1)
