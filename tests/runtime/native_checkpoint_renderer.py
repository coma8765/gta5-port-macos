"""Two independently generated, signed Automatic workers, no private inputs."""
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile

source = Path(__file__).resolve().parents[2]
build = Path(sys.argv[1]).resolve()
env = {k: v for k, v in os.environ.items() if not k.startswith(('PS5_', 'DYLD_'))}
env.update(PS5_FEX_TIMING='1', PS5_EXPERIMENT_ARM_STATIC='1')


def run(*args, status=0, **settings):
    p = subprocess.run(args, text=True, capture_output=True, env=dict(env, **settings), timeout=180)
    assert p.returncode == status, (p.returncode, p.stdout[-800:], p.stderr[-1200:])
    return p


def prepare(label, *, warm=False):
    args = ['--display-label', label] if label else []
    result = run(sys.executable, '-B', source / 'tools/arm_prebuild.py', '--build-dir',
                 build, '--source', guest, *args)
    if warm:
        report, = [json.loads(line.removeprefix('ARM_PREBUILD ')) for line in result.stderr.splitlines()
                   if line.startswith('ARM_PREBUILD ')]
        assert report['cache_hit']
    worker = Path(result.stdout.strip())
    run('/usr/bin/codesign', '--verify', '--strict', worker)
    return worker


def launch(worker, action='', compatible=True, reason='unresolved_call', extra=(), **settings):
    args = []
    if action:
        args = ['--native-checkpoint', '--checkpoint-' + action, archive]
        if compatible:
            args.append('--checkpoint-renderer-compatible')
        if action == 'save':
            args.extend(['--checkpoint-after-submission', '1'])
    p = run(worker, guest, '--auto', '--validate-runtime', *args, *extra, status=1, **settings)
    info = json.loads(p.stdout)
    assert info['reason'] == reason, (info['reason'], reason, p.stderr[-1200:])
    if reason != 'unresolved_call':
        assert not info['executed'] and not info['service_count'] and not info['retired_submissions']
        assert 'checkpoint_load_ms=' not in p.stderr
        return
    assert info['retired_submissions'] == info['retired_releases'] == info['shader_calls'] == 2
    assert info['nid'] == 'BBBBBBBBBBB' and info['workers_started'] == info['workers_exited'] == 1
    val, = [json.loads(s) for s in p.stderr.splitlines() if s.startswith('{"type":"runtime_validation"')]
    rgba = struct.pack('<QQ', *val['current']['args'][:2])
    assert rgba == b''.join(bytes([10, 1, i * 32, 255]) for i in range(4)), rgba
    if action:
        assert 'checkpoint_arm_admitted=1' in p.stderr
        row, = re.findall('checkpoint_' + action + r'_ms=(\d+) calls=(\d+) events=(\d+) flips=(\d+)', p.stderr)
        print(action, row, rgba.hex())
    if action == 'load':
        assert any(w['origin'] == 'restored' and w['dispatches'] for w in val['worker_lifecycle'])
    keys = ('guest_pc', 'trap_pc', 'return_pc', 'service_count', 'worker_calls', 'command_words',
            'mapped_bytes', 'graphics_submission', 'agc_version')
    return [info[k] for k in keys], val['current'], val['history'], row[1:] if action else None


if not __debug__:
    raise SystemExit('Run with assertions enabled')
with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    guest = root / 'guest'
    run(build / 'scoped_validation_fixture', guest, '2', 'graphics-pixels')
    a, b = prepare('Scanout'), prepare('Present')
    assert a != b and prepare('Present', warm=True) == b

    def evidence(worker, label):
        data = worker.read_bytes()
        offset, = [m.start() for m in re.finditer(b'PS5R0001', data)
                   if data[m.start()+40:m.start()+47] == label]
        record = data[offset:offset+79]
        assert hashlib.sha256(record[:47]).hexdigest() == worker.parent.name
        return data, offset, (record[8:40], record[47:])

    image, proof, contracts = evidence(b, b'Present')
    assert contracts == evidence(a, b'Scanout')[2]
    uuids = [run('dwarfdump', '--uuid', w).stdout.split()[1] for w in (a, b)]
    assert uuids[0] != uuids[1]
    print('worker UUIDs', *uuids)
    archive = root / 'exact'
    launch(a, 'save', False)
    launch(a, 'load', False)
    launch(b, 'load', False, 'checkpoint_incompatible')
    launch(b, 'load', reason='checkpoint_incompatible')
    archive = root / 'compatible'
    saved = launch(a, 'save')
    launch(b, 'load', False, 'checkpoint_incompatible')
    fresh = launch(b)
    resumed = launch(b, 'load')
    assert saved[:3] == fresh[:3] and resumed[:2] == fresh[:2]
    assert saved[3] == resumed[3]
    suffix = [c for c in fresh[2] if c['event'] > int(saved[3][1])]
    assert suffix and suffix == resumed[2] and len(suffix) < len(fresh[2])
    launch(b, 'load', reason='checkpoint_incompatible', extra=['--scoped-seconds', '120'])
    launch(b, 'load', reason='checkpoint_incompatible', PS5_EXPERIMENT_BSEARCH='1')
    launch(b, 'load', reason='checkpoint_renderer_proof', PS5_INDEXED_FIRST_DRAW='/missing')
    launch(prepare(None), 'load', reason='checkpoint_renderer_proof')
    for module in ('eboot.bin', 'sce_module/libc.prx'):
        path = guest / module
        original = path.read_bytes()
        path.write_bytes(original + b'x')
        launch(b, 'load', reason='checkpoint_incompatible')
        path.write_bytes(original)

    # Work on copies, never invalidate a shared cache slot. Re-sign each
    # changed image and refresh its exact manifest to isolate contract checks.

    def variant(case, data, *, manifest=True, hardened=True):
        slot = root / case / b.parent.name
        slot.mkdir(mode=0o700, parents=True)
        worker = slot / b.name
        worker.write_bytes(data)
        worker.chmod(0o700)
        if data != image or not hardened:
            flags = ['--options', 'runtime'] if hardened else []
            run('/usr/bin/codesign', '--force', '--sign', '-', *flags,
                '--entitlements', source / 'experiments/cpu/entitlements.plist', worker)
        run('/usr/bin/codesign', '--verify', '--strict', worker)
        if manifest:
            record = slot / 'manifest.json'
            record.write_text(json.dumps(dict(key=slot.name, sha256=hashlib.sha256(worker.read_bytes()).hexdigest())))
            record.chmod(0o600)
        return worker

    copy = variant('copy', image)
    launch(copy, 'load')
    (copy.parent / 'manifest.json').write_text(json.dumps(dict(key=copy.parent.name, sha256='0' * 64)))
    launch(copy, 'load', reason='checkpoint_renderer_proof')
    launch(variant('missing', image, manifest=False), 'load', reason='checkpoint_renderer_proof')
    launch(variant('signing', image, hardened=False), 'load', reason='checkpoint_renderer_proof')
    for case, token in [('abi', b'scoped-abi2'), ('graphics', b'video-ranges-v1')]:
        assert token in image
        launch(variant(case, image.replace(token, token[:-1] + b'9', 1)), 'load',
               reason='checkpoint_incompatible')
    for case, index in [('version', 7), ('inputs', 8), ('label', 40), ('program', 47)]:
        data = bytearray(image)
        data[proof + index] ^= 1
        launch(variant(case, data), 'load',
               reason='checkpoint_incompatible' if case == 'program' else 'checkpoint_renderer_proof')
