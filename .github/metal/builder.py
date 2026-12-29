"""Compile only the verified owner PR. The caller supplies no source or commands."""
import os
from pathlib import Path
import re
import shutil
import signal
import tarfile
import subprocess as sp
import tempfile
import time

from artifact import REPO
from receive import PODMAN, api, trusted_build

WORK = Path('/private/tmp/ps5-m1-ci')
SCRIPTS = Path(__file__).resolve().parent


def compile_release(deadline, baseline=False):
    dev = Path(sp.check_output(['/usr/bin/xcode-select', '-p'], text=True).strip())
    temp = Path(sp.check_output(['/usr/bin/getconf', 'DARWIN_USER_TEMP_DIR'], text=True).strip())
    args = ['/usr/bin/sandbox-exec', '-D', f'WORK={WORK}', '-D', f'DEVELOPER={dev.parent}',
            '-D', f'XCRUN={temp.resolve()}/xcrun_db', '-f', SCRIPTS/'build.sb', '/bin/bash', '-s']
    with (SCRIPTS/'build.sh').open() as script, (WORK/'build.log').open('w') as log:
        with sp.Popen(args, cwd=WORK, env=dict(DEVELOPER_DIR=str(dev), BASELINE=str(int(baseline)), PATH='/usr/bin:/bin'),
                      stdin=script, stdout=log, stderr=sp.STDOUT, start_new_session=True) as proc:
            try:
                if proc.wait(timeout=max(0, deadline-time.monotonic())):
                    raise RuntimeError('see build.log')
            except sp.TimeoutExpired:
                os.killpg(proc.pid, signal.SIGKILL)
                raise


def verify_active(run_id, metadata, name):
    # The overall run can remain queued while other jobs are running.
    if metadata['status'] not in ('queued', 'in_progress'):
        raise ValueError('Inactive workflow run')
    for attempt in range(3):
        jobs = api(f'/actions/runs/{run_id}/jobs?per_page=100')['jobs']
        if any(job['name'] == name and job['status'] == 'in_progress'
               and job['runner_name'] == 'ps5-m1-metal'
               and job['run_attempt'] == metadata['run_attempt'] for job in jobs):
            return
        if attempt < 2:
            time.sleep(2)
    raise ValueError('No active build job on this runner')


def fetch_source(run, sha, folder, baseline):
    # A single serial worker owns this cache outside the build sandbox.
    # Only the run's independently verified master SHA can populate it.
    cache = SCRIPTS.parent/'master-source'
    target = cache/(sha + '.tar.gz')
    if baseline:
        cache.mkdir(mode=0o700, exist_ok=True)
        if target.is_file():
            return target
    archive = folder/'source.tar.gz'
    run('/usr/bin/curl', '-fsSL', '--proto', '=https', '--connect-timeout', '8',
        '--max-time', '35', '--retry', '1', '--retry-delay', '1',
        f'https://codeload.github.com/{REPO}/tar.gz/{sha}', '-o', archive)
    if baseline:
        run('/usr/bin/tar', '-tzf', archive, stdout=sp.DEVNULL)
        with tempfile.NamedTemporaryFile(dir=cache, delete=False) as tmp:
            with archive.open('rb') as data:
                shutil.copyfileobj(data, tmp)
        Path(tmp.name).replace(target)
        for old in cache.glob('*.tar.gz'):
            if old != target:
                old.unlink()
        return target
    return archive


def build(key, run_id, number, sha, deadline, baseline=None):
    start = time.monotonic()
    metadata = trusted_build(run_id, number, sha)
    if baseline is not None or metadata['status'] != 'in_progress':
        verify_active(run_id, metadata, 'Animal Well frames (master)' if baseline else 'Build')
    if WORK.is_symlink() or WORK.stat().st_uid != os.getuid() or WORK.stat().st_mode & 0o077:
        raise ValueError('Invalid workspace')

    if baseline is not None:
        # Pin the GitHub run's base, never accept a caller-selected ref.
        sha = next(pr['base']['sha'] for pr in metadata['pull_requests']
                   if pr['number'] == int(number) and pr['base']['ref'] == 'master')
        if not re.fullmatch('[a-f0-9]{40}|[a-f0-9]{64}', sha):
            raise ValueError('Invalid master revision')

    def run(*args, **kwargs):
        sp.run(args, check=True, timeout=max(0, deadline-time.monotonic()), **kwargs)

    with tempfile.TemporaryDirectory(dir=WORK) as folder:
        archive = fetch_source(run, sha, Path(folder), baseline is not None)
        source = Path(folder)/'src'
        source.mkdir()
        run('/usr/bin/tar', '-xzf', archive, '--strip-components=1', '-C', source)
        # Preserve timestamps of unchanged inputs for Ninja, including across PRs.
        run('/usr/bin/rsync', '-rcpl', '--delete', str(source) + '/', WORK/'src')
    ready = time.monotonic()
    products = WORK/'products.tar'
    products.unlink(missing_ok=True)
    compile_release(deadline, baseline is not None)
    done = time.monotonic()
    if products.is_symlink() or not products.is_file():
        raise ValueError('Invalid build output')
    if baseline is not None:
        with tarfile.open(products, 'r:') as bundle:
            item = bundle.getmember('ps5-cli-macos-arm64.zip')
            if not item.isfile() or not 0 < item.size <= 100 << 20:
                raise ValueError('Invalid baseline package')
            with baseline.open('xb') as output:
                shutil.copyfileobj(bundle.extractfile(item), output)
        products.unlink()
        return sha
    with products.open('rb') as data:
        run(PODMAN, 'exec', '-i', 'ps5-metal', 'tar', '-xf', '-', '-C', f'/tmp/{key}.out', stdin=data)
    products.unlink()
    return (f'M1 Pro · PR head {sha[:12]} · verify and fetch {ready-start:.2f} s · '
            f'build and package {done-ready:.2f} s · transfer {time.monotonic()-done:.2f} s')
