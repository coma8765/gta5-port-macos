"""Run the real owner path on generated applications. Never score it."""
from contextlib import nullcontext
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / '.github'))
import cold_benchmark as cold
import signed_workers
from test_analyze_eboot import comparator, comparison_image


def main(build, fixture):
    os.umask(0o077)
    with cold.bench.host_lock() as lease, tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp).resolve()
        platform, comparison = root / 'platform', root / 'comparison'
        subprocess.run([fixture, platform, '1', 'platform'], check=True)
        (comparison / 'sce_sys').mkdir(parents=True)
        (comparison / 'sce_sys/param.json').write_text('{}')
        (comparison / 'eboot.bin').write_bytes(comparison_image(comparator(2), comparator(4)))
        for source in (platform, comparison):
            folder = root / (source.name + '-trial') / 'attempt'
            folder.mkdir(parents=True)
            report = {}
            # Exercise receipt creation, signing, verification and reuse on any
            # build host. Never enter the private series ledger or publish times.
            with patch.object(cold.cold_host, 'monitor', return_value=nullcontext({})):
                cold.trial(folder, 'fixture', source, build, lease, report)
            cold.check(report['warm']['cache_hit'] and not report['helper']['cache_hit'])
            inventory, production = report['inventory'], report['production']
            cold.check(inventory['decoded'] >= inventory['lowered'] > 0)
            cold.check(production['generated_bytes'] > production['cpp_bytes'] > 0)
            cold.check(min(production[k] for k in ('worker_bytes', 'peak_rss_bytes', 'assembly_ns')) > 0)
            receipt, warm = [json.loads((folder / 'build' / name).read_bytes())
                             for name in ('cold.json', 'warm.json')]
            signed_workers.producers(report, receipt, warm, build=folder / 'build')
            worker = json.loads((folder / 'worker.json').read_bytes())
            linked = signed_workers.linked_program.inventory(Path(worker['path']))
            cold.check(linked['entries'] == inventory['lowered'])
            cold.check(sum(report['stages_ns'].values()) == report['outer_ns'])
            if source == comparison:
                cold.check(sum('--prove-comparators' in cmd for cmd in receipt['commands']) == 1)


if __name__ == '__main__':
    main(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve())
