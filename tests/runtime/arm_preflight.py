"""Check the dedicated capability command without loading an image or qualifying a backend."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def test(live):
    with tempfile.TemporaryDirectory() as folder:
        source = Path(folder) / 'not-a-game'
        source.write_bytes(b'fixture')
        env = {k: v for k, v in os.environ.items() if not k.startswith(('PS5_', 'DYLD_'))}

        def probe(*, opt='1', mode='cold', path=source, extra=(), valid=False):
            settings = dict(env, PS5_ARM_COLD_CASE=mode)
            if opt is not None:
                settings['PS5_EXPERIMENT_ARM_COLD'] = opt
            p = subprocess.run([live, path, '--arm-cold-preflight', *extra], env=settings, cwd=folder,
                               capture_output=True, timeout=15, text=True)
            if p.returncode != (1 if valid else 2) or p.stdout or 'CPU_BACKEND' in p.stderr:
                raise RuntimeError('probe reached a launcher or returned an unexpected result')
            if not valid:
                if 'ARM_STARTUP' in p.stderr:
                    raise RuntimeError('invalid command produced a capability receipt')
                return
            line, = p.stderr.splitlines()
            row = json.loads(line.removeprefix('ARM_STARTUP '))
            expected = 'cold_compiler_unavailable' if mode == 'cold' else 'warm_loader_unavailable'
            if (not line.startswith('ARM_STARTUP ') or row['status'] != 'unsupported' or
                    row['reason'] != ('prelinked_program' if row['prelinked'] else expected) or
                    row['image_ready_ns'] is not None or row['pending'] or
                    row['training_reads'] or row['cache_reads']):
                raise RuntimeError('unexpected preflight receipt')

        for value in (None, '0', 'true'):
            probe(opt=value)
        for value in ('', 'optimized', 'unsupported'):
            probe(mode=value)
        probe(path=source.parent / 'missing')
        probe(extra=('--execute-launch',))
        probe(valid=True)
        probe(mode='warm', valid=True)


if __name__ == '__main__':
    test(Path(sys.argv[1]).resolve(strict=True))
