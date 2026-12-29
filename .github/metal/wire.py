"""Single-slot bridge. The Mac initiates this pipe via podman exec."""
from pathlib import Path
import re
import sys
import time

request = Path('/tmp/metal-request')
while True:
    if not request.exists():
        time.sleep(.05)
        continue
    with request.open('rb') as f:
        line = f.read(80)
    request.unlink()
    if not re.fullmatch(rb'[0-9a-f]{32} (check|photo|video)', line):
        continue
    print(line.decode(), flush=True)
    answer = sys.stdin.readline()
    if not answer:
        break
    path = Path('/tmp/' + line[:32].decode())
    path.with_suffix('.tmp').write_text(answer)
    path.with_suffix('.tmp').replace(path)
