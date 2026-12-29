"""Request the current trusted PR build from the single physical worker."""
import json
import os
from pathlib import Path
import secrets
import shutil
import time

pr = json.loads(Path(os.environ['GITHUB_EVENT_PATH']).read_text())['pull_request']
run = os.environ['GITHUB_RUN_ID']
sha = pr['head']['sha']
key = secrets.token_hex(16)
result = Path('/tmp') / key
expires = int(time.time()) + 235
dest = Path('/tmp') / (key + '.out')
dest.mkdir(mode=0o700)
try:
    result.write_text(f"{key} build {run} {pr['number']} {sha} {expires}")
    result.replace('/tmp/metal-request')
    while not result.exists():
        if time.time() > expires + 5:
            raise TimeoutError('Physical build timed out')
        time.sleep(.2)
    info = json.loads(result.read_text())
    result.unlink()
    print(info['message'])
    if not info['ok']:
        raise SystemExit(1)
    for name in ('checks.tar.zst', 'ps5-cli-macos-arm64.zip', 'ps5-gui-macos-arm64.zip', 'metal-bin'):
        path = Path(name)
        if path.is_dir():
            shutil.rmtree(path)
        shutil.move(dest / name, path)
    with open(os.environ['GITHUB_STEP_SUMMARY'], 'a') as summary:
        print(info['message'], file=summary)
finally:
    shutil.rmtree(dest)
