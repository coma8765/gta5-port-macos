"""Pin the actual source dependencies of staged GPU checks."""
import hashlib
import json
from pathlib import Path
import sys

source, build = [Path(arg).resolve() for arg in sys.argv[1:]]
files = {}
for target in ('texture_copy_test', 'ui_scene_test', 'ps5_guest_window', 'ps5_gpu_metal', 'ps5_gpu', 'ui_scene'):
    roots = list(build.glob('**/CMakeFiles/' + target + '.dir'))
    deps = [p for root in roots for p in root.rglob('*.o.d')]
    if not deps:
        sys.exit('Build target first: ' + target)
    for path in deps:
        for word in path.read_text().split():
            if not word.startswith(str(source) + '/'):
                continue
            src = Path(word).resolve()
            data = src.read_bytes()
            files[str(src.relative_to(source))] = hashlib.sha256(b'blob %d\0' % len(data) + data).hexdigest()
print(json.dumps(files, sort_keys=True, indent=2))
