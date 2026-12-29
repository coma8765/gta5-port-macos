"""Use only the staged tools, never check out or execute PR contents."""
import datetime
import json
import os
from pathlib import Path
import secrets
import time
import urllib.request

env = os.environ
repo = env['GITHUB_REPOSITORY']
event = json.loads(Path(env['GITHUB_EVENT_PATH']).read_text())
pr = event['pull_request']
sha = pr['head']['sha']
label = event['label']['name'] if event['action'] == 'labeled' else ''
mode = {'metal-photo': 'photo', 'metal-video': 'video'}.get(label, 'check')
run = '/actions/runs/' + env['GITHUB_RUN_ID']
issue = '/issues/' + str(pr['number'])
start = time.monotonic()


def api(path, data=None, method=None):
    req = urllib.request.Request('https://api.github.com/repos/' + repo + path,
        data=json.dumps(data).encode() if data else None, method=method,
        headers={'Authorization': 'Bearer ' + env['GH_TOKEN'], 'Content-Type': 'application/json'})
    with urllib.request.urlopen(req, timeout=6) as response:
        return json.loads(response.read() or b'null')


def request():
    key = secrets.token_hex(16)
    result = Path('/tmp/' + key)
    result.write_text(key + ' ' + mode)
    result.replace('/tmp/metal-request')
    while not result.exists():
        if time.monotonic() - start > (15 if mode == 'check' else 273):
            raise TimeoutError
        time.sleep(.05)
    info = json.loads(result.read_text())
    result.unlink()
    return key, info


marker = '<!-- ps5-m1-' + mode + ' -->'
lines = [marker, f'### Metal {mode} · Apple M1 Pro · [`{sha[:10]}`](https://github.com/{repo}{run})']
ok = False
try:
    key, info = request()
    # The Linux VM and macOS host clocks can differ by tens of milliseconds.
    overhead = time.monotonic() - start - info['seconds']
    lines.append(f"Bridge round trip excluding host work {overhead:.2f} s. Host work {info['seconds']:.2f} s.")
    lines.append(info['message'])
    if info.get('file'):
        lines.append(f"Private capture on the Mac at `~/ps5-metal-ci/captures/{key}/{info['file']}`.")
    created = datetime.datetime.fromisoformat(api(run)['created_at'].replace('Z', '+00:00'))
    lines.append(f"Run creation to host start including queue {info['start'] - created.timestamp():.1f} s.")
    tree = api('/git/trees/' + sha + '?recursive=1')
    actual = {i['path']: i['sha'] for i in tree['tree']}
    pinned = json.loads(Path('/opt/metal/manifest.json').read_text())
    changed = sum(actual.get(path) != digest for path, digest in pinned.items())
    lines.append(f"Staged GPU binaries · {changed} of {len(pinned)} tracked source dependencies differ. "
                 "Game captures use a fixed reference build.")
    ok = info['ok'] and not tree['truncated'] and not changed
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
