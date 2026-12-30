"""Run the real owner path on a generated application with one library. Never score it."""
from contextlib import nullcontext
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / '.github'))
import cold_benchmark as cold


def main(build, fixture):
    os.umask(0o077)
    with cold.bench.host_lock() as lease, tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp).resolve()
        source, folder = root / 'fixture', root / 'attempt'
        folder.mkdir()
        subprocess.run([fixture, source, '1', 'platform'], check=True)
        report = {}
        # Exercise receipt creation, signing, verification and reuse on any
        # build host. Never enter the private series ledger or publish times.
        with patch.object(cold.cold_host, 'monitor', return_value=nullcontext({})):
            cold.trial(folder, 'fixture', source, build, lease, report)
        cold.check(report['warm']['cache_hit'] and not report['helper']['cache_hit'])
        cold.check(sum(report['stages_ns'].values()) == report['outer_ns'])


if __name__ == '__main__':
    main(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve())
