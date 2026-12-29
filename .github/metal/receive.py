"""Host-side verification. Never trust the container's archive or metadata."""
import hashlib
import json
from pathlib import Path
import shutil
import socket
import stat
import subprocess
import time
import urllib.error
import urllib.request
import zipfile

from artifact import REPO, OWNER, select, verify_build

PROGRAMS = {'texture_copy_test', 'ui_scene_test'}
PODMAN = '/opt/homebrew/bin/podman'


def api(path):
    request = urllib.request.Request('https://api.github.com/repos/' + REPO + path,
                                     headers={'Cache-Control': 'no-cache'})
    for attempt in range(2):
        try:
            with urllib.request.urlopen(request, timeout=8) as reply:
                return json.load(reply)
        except urllib.error.HTTPError as error:
            if attempt or error.code not in (502, 503, 504):
                raise
        except (TimeoutError, socket.timeout, urllib.error.URLError):
            if attempt:
                raise
        time.sleep(1)


def receive(key, item, work, deadline):
    archive = work / str(item['id'])
    digest = hashlib.sha256()
    size = item['size_in_bytes']
    # Fixed destination, bounded byte count. No container access to the host.
    with archive.open('xb') as out:
        subprocess.run([PODMAN, 'exec', 'ps5-metal', 'head', '-c', str(size + 1),
                        f"/tmp/{key}.artifacts/{item['id']}"], check=True, stdout=out,
                       timeout=max(0, deadline-time.monotonic()))
    with archive.open('rb') as data:
        for block in iter(lambda: data.read(1048576), b''):
            digest.update(block)
    if archive.stat().st_size != size or 'sha256:' + digest.hexdigest() != item['digest']:
        raise ValueError('CI artifact integrity mismatch')
    return archive


def unpack(archive, work, cli=False):
    with zipfile.ZipFile(archive) as z:
        entries = z.infolist()
        if len(entries) > 2048 or sum(e.file_size for e in entries) > (512 if cli else 16) << 20:
            raise ValueError('Oversize artifact')
        if not cli and (len(entries) != 2 or set(z.namelist()) != PROGRAMS):
            raise ValueError('Expected exactly two Metal probes')
        for entry in entries:
            name = Path(entry.filename)
            if (name.is_absolute() or '..' in name.parts or stat.S_ISLNK(entry.external_attr >> 16)
                    or (cli and name.parts[0] != 'ps5-cli')):
                raise ValueError('Invalid archive entry')
            if entry.is_dir():
                continue
            path = work / name
            path.parent.mkdir(parents=True, exist_ok=True)
            with z.open(entry) as data, path.open('xb') as output:
                shutil.copyfileobj(data, output)
            path.chmod(0o700 if not cli or entry.external_attr >> 16 & 0o111 else 0o600)


def trusted_build(run_id, number, sha):
    run = '/actions/runs/' + run_id
    build = api(run)
    pr = api('/pulls/' + number)
    if pr['head']['sha'] != sha:
        # GitHub can briefly return the previous PR head on synchronize.
        # Re-read before rejecting. Never authorize a mismatched head.
        time.sleep(2)
        pr = api('/pulls/' + number)
    if (pr['state'] != 'open' or pr['user']['login'] != OWNER or pr['head']['sha'] != sha or
            pr['head']['repo']['full_name'] != REPO or pr['base']['ref'] != 'master'):
        raise ValueError('PR head changed or is not trusted')
    verify_build(build, int(number), sha)
    return build


def prepare(key, mode, run_id, number, sha, work, deadline):
    build = trusted_build(run_id, number, sha)
    items = select(build, api('/actions/runs/' + run_id + '/artifacts')['artifacts'], int(number), sha, mode != 'check')
    for i, item in enumerate(items):
        archive = receive(key, item, work, deadline)
        unpack(archive, work if not i else work.parent/'preview', cli=i == 1)
        archive.unlink()
    programs = [work/name for name in sorted(PROGRAMS)]
    if mode != 'check':
        programs.append(work.parent/'preview/ps5-cli/ps5_live')
    for program in programs:
        subprocess.run(['/usr/bin/codesign', '--verify', '--strict', program], check=True,
                       timeout=max(0, deadline-time.monotonic()))
    return items[0]['digest']
