"""Exercise locally generated ARM64 owners and a checked refusal with no game files."""
from concurrent.futures import ThreadPoolExecutor
from itertools import product
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]


# Marker arguments, callback returns without an import, and every service
# after the CRT calls in scoped_validation_fixture.cpp. Plugin startup and
# shutdown contribute five returns. NetCtl delivers two more callbacks.
SERVICE_GUESTS = {
    # Pool budget, absent authorities, HTTP status and reachability.
    'offline': ([8192, 0, 0, 0], 0, (
        'dgJBaeJnGpo rMyh97BU5pY hdpVEUDFW3s TDfQqO-gMbY 3JCe3lCbQ8A +wCt7fCijgk '
        'mmyOCxQMVYQ rbqZig38AT8 9XYJwCf3lEA mmyOCxQMVYQ IZ-qjhRqvjk rbqZig38AT8 '
        'c8D9qIjo8EY YiBUtz-pGkc rbqZig38AT8 0K1yQ6Lv-Yc K7RlrTkI-mw e-ZuhGEoeC4 '
        'g8cM39EUZ6o amuBfI-AQc4 amuBfI-AQc4 SUEVes8gvmw 3hBvwqEwqj8 3hBvwqEwqj8 eR2bZFAAU0Q')),
    # The plugin sees the completed VR setup. Both dialogs report cancellation.
    'dialogs': ([1, 13, 1, 42], 5, (
        'g8cM39EUZ6o sTFqbfXJGG4 loE6cNuCUtk KHfpjj9Pucg wzvqT4UqKX8 KHfpjj9Pucg '
        'QKd0qM58Qes -umGRHNUiZU ZeYpKhsLfG0 zdgiIPRqET4 eR2bZFAAU0Q g8cM39EUZ6o '
        's9e3+YpRnzw 4tPhsP6FpDI ERKzksauAJA hay1CfTmLyA fH46Lag88XY ERKzksauAJA '
        'yEiJ-qqr6Cg YuH2FA7azqQ eR2bZFAAU0Q')),
    # NetCtl delivers 3 then 5 once each and drops the third registration.
    'net-plugin': ([13, 35, 42], 7, (
        'wzvqT4UqKX8 Rbvt+5Y2iEw JO4yuTuMoKI UJ+Z7Q+4ck0 UJ+Z7Q+4ck0 iQw3iQPhvUQ '
        'iQw3iQPhvUQ UJ+Z7Q+4ck0 Z4wwCFiBELQ iQw3iQPhvUQ Rqm2OnZMCz0 QKd0qM58Qes')),
    # Three submissions each replay both cleared buffers in order.
    'agc-multi': ([0x11000100, 0x02480203, 99, 4], 0, (
        '23LRUSvYu1M B+vc2AO2Zrc 7oxv3PPCumo L-Q3LEjIbgA 6nths4DHNrs '
        'AAeX-U5-P3M vieBRwlh1Lw 6UzEidRZwkg +T8Xo6LtFJI HF3YllT3mXU')),
}


def check_trace(report, mode, iterations):
    # The synthetic ELF in scoped_validation_fixture.cpp has fixed call sites.
    # For the register probes, also check arguments left by previous calls.
    calls = []

    def call(event, nid, trap, caller, args, result=0, module='libc.prx'):
        status = 'returned' if result is not None else 'no_direct_return'
        row = dict(event=event, thread=0, module=module, nid=nid, trap_pc=trap, guest_pc=trap + 1,
                   return_pc=caller, args=args + [0] * (6 - len(args)), result=result, status=status)
        if nid == '8G2LB+A3rzg':
            row['service'] = 'atexit'
        calls.append(row)

    # The CRT passes the argument record and exit hook, then registers the
    # hook and the image's single-RET initializer.
    hook = 0x70001001
    call(1, 'bzQExy189ZI', 0x700030b0, 0x801119, [0x7ffeffd0, hook])
    call(2, '8G2LB+A3rzg', 0x700030c0, 0x801121, [hook, hook])
    call(3, '8G2LB+A3rzg', 0x700030c0, 0x80112d, [0x801200, hook])
    if mode == 'static':
        for event, counter in enumerate(range(iterations, 0, -1), 4):
            call(event, '8G2LB+A3rzg', 0x700030c0, 0x801142, [0, counter])
        last, marker, args = iterations + 4, 0x801155, [1, 1]
    elif mode == 'core':
        # The first two once calls resume via callbacks at events 5 and 7.
        # The third reads the published flag and returns directly.
        callback, count, payload = 0x801800, 0x804104, 0x50000010
        once = [0x804100, callback, count]
        call(4, 'DiGVep5yB5w', 0x70002130, 0x80151a, once, None)
        call(6, 'DiGVep5yB5w', 0x70002130, 0x80153a, once, None)
        call(8, 'DiGVep5yB5w', 0x70002130, 0x80155a, once, 1)
        call(9, 'cfAXurvfl5o', 0x70002132, 0x80156a, [16, callback, count], payload)
        call(10, 'PsrRUg671K0', 0x70002136, 0x801575, [payload, callback, count], payload)
        call(11, 'MQFPAqQPt1s', 0x70002138, 0x80157d, [payload, callback, count], payload)
        call(12, 'h8GwqPFbu6I', 0x700032b0, 0x801594, [payload, 16, 42, 16])
        call(13, 'MQFPAqQPt1s', 0x70002138, 0x8015ae, [payload, 16, 42, 16], 42)
        call(14, 'QBi7HCK03hw', 0x70002382, 0x8015bf, [4, 0x804120, 42, 16], module='libkernel.prx')
        call(15, 'jfRI3snge3o', 0x70002126, 0x8015d1, [0x804140, 0x804120, 42, 16])
        call(16, '802pFCwC9w0', 0x70002140, 0x8015ed, [15, 12, 3], 5)
        error = (1 << 64) - 1
        call(17, 'AqBioC2vF3I', 0x700022da, 0x801606, [77, 12], error, 'libkernel.prx')
        last, marker, args = 18, 0x80161a, [1, 2, error]

    elif mode == 'platform':
        system, remote = 'libSceSystemService.prx', 'libSceRemoteplay.prx'
        video, audio = 'libSceVideoOut.prx', 'libSceAudioOut.prx'
        query = [0, 0x804100, 65]
        call(4, 'SsC-m-S9JTA', 0x70002650, 0x801516, [6, 0x804100, 65], 0, system)
        call(5, '3s8cHiCBKBE', 0x70002656, 0x801525, query, 0, system)
        call(6, 'dKadqZFgKKQ', 0x70003dd0, 0x801532, query, 0x80bc0002, 'libSceIme.prx')
        call(7, 'g3PNjYKWqnQ', 0x70003dd4, 0x80153f, query, 0x80fc0004, remote)
        call(8, 'k1SwgkMSOM8', 0x70003dd2, 0x801550, [0, 0, 65], 0, remote)
        call(9, 'k1SwgkMSOM8', 0x70003dd2, 0x80155d, [0, 0, 65], 0x80fc0003, remote)
        call(10, 'g3PNjYKWqnQ', 0x70003dd4, 0x801571, [0, 0x804150, 65], 0, remote)

        # The plugin checks Remote Play in DT_INIT. Two startup callbacks
        # and three shutdown callbacks return without additional imports.
        log, output = 0x804160, 0x804164
        # scoped_extensions.hpp places the kernel group after 83 two-byte slots.
        kernel = 0x70003e00 + 2 * 83
        call(11, 'wzvqT4UqKX8', kernel + 2 * 6, 0x80159d, [0x804200, 4, log, 0, 0, output], 1, 'libkernel.prx')
        # The module receives (size, data, nullptr) at both start and stop.
        call(12, 'g3PNjYKWqnQ', 0x70003dd4, 0x100001207, [4, log, 0, 0, 0, output], 0, remote)
        call(15, 'QKd0qM58Qes', kernel + 2 * 8, 0x8015c7, [1, 4, log, 0, 0, output], 0, 'libkernel.prx')
        # The plugin leaves its private lifecycle count in ECX after fini.
        stopped = [4, log, 0, 1465, 0, output]
        call(19, 'BOwybKVa3Do', 0x70003dd6, 0x8015d4, stopped, 0, remote)
        call(20, 'g3PNjYKWqnQ', 0x70003dd4, 0x8015e1, stopped, 0x80fc0004, remote)

        port = [1, 1, 0, 0, 0, output]
        call(21, 'Up36PTk687E', 0x7000002a, 0x8015f9, [255, 0, 0, 0, 0, output], 1, video)
        call(22, 'Nv8c-Kb+DUM', 0x70002616, 0x801617, port, 1, video)
        call(23, 'zgXifHT9ErY', 0x70002614, 0x801629, port, 0, video)
        call(24, 'uquVH4-Du78', 0x70002602, 0x801636, port, 0, video)
        call(25, 'zgXifHT9ErY', 0x70002614, 0x801643, port, 0x8029000b, video)
        call(26, 'JfEPXVxhFqA', 0x70002680, 0x801650, port, 0, audio)
        state = [1, 0x804180, 0, 256, 48000, 1]
        call(27, 'ekNvsT22rsY', 0x70002682, 0x801677, [255, 0, 0, 256, 48000, 1], 1, audio)
        call(28, 'GrQ9s4IrNaQ', 0x7000268a, 0x801690, state, 0, audio)
        call(29, 's1--uE9mBFw', 0x70002684, 0x80169d, state, 0, audio)
        # System name, disconnected status, plugin init/fini log and stereo route.
        last, marker, args = 30, 0x8016c2, [int.from_bytes(b'PS5\0', 'little'), 0, 13, 0x20001, 48000, 1]

    if mode in SERVICE_GUESTS:
        args, callbacks, sequence = SERVICE_GUESTS[mode]
        services = sequence.split()
        count = len(calls) + len(services)
        last = count + callbacks + 1
        history, current = report['history'], report['current']
        assert history[:3] == calls, history[:3]
        assert [row['nid'] for row in history[3:]] == services, history
        assert current['event'] == last and current['status'] == 'failed', current
        assert current['nid'] == 'BBBBBBBBBBB' and current['args'][:len(args)] == args, current
        if mode == 'offline':
            # Disconnected, cancelled, and a stale handle after context retirement.
            assert [row['result'] for row in history if row['nid'] == 'rbqZig38AT8'] == [
                0x80431063, 0x817b1080, 0x817b1100], history
    else:
        call(last, 'BBBBBBBBBBB', 0x71000000, marker, args, None)
        current = calls.pop()
        current['status'] = 'failed'
        assert report['current'] == current, report['current']
        count = len(calls)
        for actual, expected in zip(report['history'], calls):
            assert actual == expected, (actual, expected)
    assert report['event'] == last and report['service_count'] == len(report['history']) == count, mode
    # Each event costs one dispatch on the original main thread. The final
    # unresolved import is observed but does not complete a service.
    worker = dict(generation=1, origin='main', state='runnable', created_event=0,
                  first_dispatch_event=1, first_tick=1, last_dispatch_event=last, last_tick=last,
                  dispatches=last, budget_exits=0, last_budget_event=0, parks=0, last_park_event=0,
                  fresh_services=count + 1, last_service_event=last, saved_resumes=0,
                  last_resume_event=0, service_count_before=count, retired_event=0)
    assert report['worker_lifecycle'] == [worker] and not report['worker_retirements_dropped'], report['worker_lifecycle']


def check(build, fixture, folder):
    clean = {k: v for k, v in os.environ.items() if not k.startswith(('PS5_', 'DYLD_'))}
    env = dict(clean, PS5_EXPERIMENT_ARM_STATIC='1', PS5_FEX_TIMING='1')
    a, b = folder / 'first game', folder / 'second'
    core, platform = folder / 'core', folder / 'platform'
    games = {a: ('static', 11), b: ('static', 23), core: ('core', 1), platform: ('platform', 1)}
    games.update({folder / mode: (mode, 1) for mode in SERVICE_GUESTS})
    for game, (mode, count) in games.items():
        subprocess.run([fixture, game, str(count), mode], check=True)
    cmd = [sys.executable, '-B', ROOT / 'tools/arm_prebuild.py', '--build-dir', build]
    def prepare(game):
        p = subprocess.run([*cmd, '--source', game], env=env, capture_output=True, text=True)
        assert not p.returncode, p.stderr[-1000:]
        report, = [json.loads(s.partition(' ')[2]) for s in p.stderr.splitlines() if s.startswith('ARM_PREBUILD ')]
        worker = Path(p.stdout.strip())
        assert worker.parent.parent == build / '.arm-static' and worker.name == 'ps5_live'
        assert report['cache_hit'] == (report['compile_ms'] == 0)
        if (game / 'Media/Modules').is_dir() and not report['cache_hit']:
            assert report['library_images'] == 1
        assert report['identity_ms'] >= 0 and report['verify_ms'] >= 0
        if report['cache_hit']:
            assert report['discovery_ms'] == report['generation_ms'] == report['emit_ms'] == 0
        else:
            assert 0 < report['discovery_ms'] < report['emit_ms']
            assert report['generation_ms'] == report['emit_ms'] - report['discovery_ms']
            assert report['image_units'] >= 2
            assert 0 < report['slowest_resume_ms'] <= report['compile_ms']
            assert 0 < max(report['owner_ms'], report['slowest_image_ms']) <= report['compile_ms']
            assert 1 <= report['compile_workers'] <= report['compile_cpu_limit']
        return worker, report['cache_hit']

    def run(worker, source, *, explicit=True, mismatch=False):
        flags = ['--native-arm64'] if explicit else []
        p = subprocess.run([worker, source, '--execute-session', *flags, '--validate-runtime'],
                           env=env if explicit else clean, capture_output=True, text=True, timeout=240)
        assert p.returncode == 1, (p.returncode, p.stderr[-500:])
        assert 'ARM_LAUNCH ' not in p.stderr
        info = json.loads(p.stdout)
        if mismatch:
            assert info['reason'] == 'arm_program_not_admitted' and not info['executed'], info
            assert 'ARM_STATIC_OWNER ' not in p.stderr
            return
        assert p.stderr.count('ARM_STATIC_OWNER admitted=1') == 1, p.stderr[-500:]
        assert info['reason'] == 'unresolved_call' and info['executed'], info
        report, = [json.loads(line) for line in p.stderr.splitlines()
                   if line.startswith('{"type":"runtime_validation"')]
        assert report['service_count'] == info['service_count'], info
        if source == platform:
            assert info['abnormal_termination_reports'] == 1, info
        if source == folder / 'agc-multi':
            assert info['retired_submissions'] == info['retired_releases'] == 3, info
        check_trace(report, *games[source])
        return report['current'], report['history'], report['worker_lifecycle']

    def compare(worker, source):
        result = run(worker, source)
        assert result == run(worker, source, explicit=False)
        return result

    for game, (mode, _) in games.items():
        if mode == 'static':
            continue  # The loop guests also exercise the compiler cache below.
        worker, _ = prepare(game)
        if mode == 'agc-multi':
            paused = subprocess.run([worker, game, '--execute-session', '--native-arm64',
                                     '--stop-after-first-submission'],
                                    env=env, capture_output=True, check=True, timeout=60)
            boundary = json.loads(paused.stdout)
            assert boundary['reason'] == 'submission_ready'
            assert boundary['retired_submissions'] == boundary['retired_releases'] == 0
        compare(worker, game)

    # Each switch must leave the other family and lifecycle calls alone.
    def callback_modes():
        for proofs, search in product('01', repeat=2):
            yield proofs, search, dict(env, PS5_CALLBACK_TIMING='1',
                                       PS5_EXPERIMENT_CALLBACK_PROOFS=proofs,
                                       PS5_EXPERIMENT_BSEARCH=search)

    # Matching RX entry, changed target on failure, then an already-set flag.
    # Neither comparator experiment grants a shortcut to a lifecycle callback.
    game = folder / 'once-targets'
    subprocess.run([fixture, game, '1', game.name], check=True)
    worker, _ = prepare(game)
    states = []
    for _, _, probe in callback_modes():
        p = subprocess.run([worker, game, '--execute-session', '--native-arm64', '--validate-runtime'],
                           env=probe, capture_output=True, text=True, timeout=240)
        assert p.returncode == 1 and json.loads(p.stdout)['reason'] == 'unresolved_call'
        assert p.stderr.count('ARM_STATIC_OWNER admitted=1') == 1
        report, = [json.loads(line) for line in p.stderr.splitlines()
                   if line.startswith('{"type":"runtime_validation"')]
        assert report['current']['args'][:2] == [1, 0x12]
        calls = [e for e in report['history'] if e['nid'] == 'DiGVep5yB5w']
        assert [e['event'] for e in calls] == [5, 8, 10]
        assert [e['status'] for e in calls] == ['no_direct_return'] * 2 + ['returned']
        registration = report['history'][3]
        assert registration['service'] == 'atexit' and calls[0]['args'][1] == registration['args'][0]
        assert calls[0]['args'][1] != calls[1]['args'][1]
        assert calls[2]['result'] == 1 and report['history'][5]['args'][0] == 0
        line, = [s for s in p.stderr.splitlines() if s.startswith('CALLBACK_TOTAL phase=startup family=once ')]
        row = {k: int(v) for k, v in (field.split('=') for field in line.split()[3:])}
        assert (row['requests'], row['native'], row['invocations'], row['returns']) == (3, 1, 2, 2)
        assert not any(row[k] for k in ('unmatched', 'cancelled', 'pending'))
        states.append((json.loads(p.stdout), report))
    assert all(state == states[0] for state in states[1:])

    # A nested service completes before the owner returns. A checkpoint
    # here would lose the pending flag and its host-side continuation.
    archive = folder / 'pending-once'
    p = subprocess.run([worker, game, '--auto', '--native-checkpoint', '--checkpoint-save', archive,
                        '--checkpoint-after-calls', '5'], env=env, capture_output=True, text=True, timeout=240)
    assert p.returncode == 1 and json.loads(p.stdout)['reason'] == 'checkpoint_pending_once'
    assert not archive.exists()

    # Every successful probe checks RAX, final RSI and the residual stack
    # frame in guest code. The mutable leaf also checks the entire argument trace.
    for mode in ('search-proof', 'search-effects', 'search-guards'):
        game = folder / mode
        subprocess.run([fixture, game, '3', mode], check=True)
        worker, _ = prepare(game)
        states = []
        for _, enabled, probe in callback_modes():
            p = subprocess.run([worker, game, '--execute-session', '--native-arm64', '--large-mappings',
                                '--validate-runtime'], env=probe, capture_output=True, text=True, timeout=240)
            assert p.returncode == 1 and json.loads(p.stdout)['reason'] == 'unresolved_call'
            report, = [json.loads(line) for line in p.stderr.splitlines()
                       if line.startswith('{"type":"runtime_validation"')]
            line, = [s for s in p.stderr.splitlines() if s.startswith('CALLBACK_TOTAL phase=startup family=bsearch ')]
            row = {k: int(v) for k, v in (field.split('=') for field in line.split()[3:])}
            fast = mode == 'search-proof' and enabled == '1'
            guards = mode == 'search-guards'
            requests, native = (4, 1) if guards else (15, 15 if fast else 0)
            calls = 3 if guards else 0 if fast else 33
            assert (row['requests'], row['native'], row['completed']) == (requests, native, requests - native)
            assert row['prepared'] == row['invocations'] == row['returns'] == calls
            assert not any(row[k] for k in ('unmatched', 'cancelled', 'pending'))
            if not guards:
                assert report['current']['args'][0] == (11 if mode == 'search-effects' else 0)
            assert report['event'] == requests + calls + 4
            if mode == 'search-proof':
                # Eliminated callbacks remove dispatches. Compare all service
                # arguments, statuses and results independently of event IDs.
                report = [dict(entry, event=None) for entry in [*report['history'], report['current']]]
            states.append((json.loads(p.stdout), report))
        assert all(state == states[0] for state in states[1:]), mode

    # Same signed worker, live registers and service history on both paths.
    # The effectful comparator records every ordered pair in guest memory.
    # Same RX and service site, different data. A countdown of four selects
    # the first body on even iterations in the alternating case.
    dispatch = {'sort-miss': 0, 'sort-mixed': 10, 'sort-hit': 20}
    baseline = None
    for mode in ('sort-proof', 'sort-effects', *dispatch):
        count = 4 if mode in dispatch else 3
        game = folder / mode
        subprocess.run([fixture, game, str(count), mode], check=True)
        worker, _ = prepare(game)
        states = []
        for enabled, _, probe in callback_modes():
            p = subprocess.run([worker, game, '--execute-session', '--native-arm64', '--large-mappings',
                                '--validate-runtime'], env=probe, capture_output=True, text=True, timeout=240)
            assert p.returncode == 1 and json.loads(p.stdout)['reason'] == 'unresolved_call'
            report, = [json.loads(line) for line in p.stderr.splitlines()
                       if line.startswith('{"type":"runtime_validation"')]
            states.append((json.loads(p.stdout), report))
            line, = [s for s in p.stderr.splitlines() if s.startswith('CALLBACK_TOTAL phase=startup family=qsort ')]
            q = {k: int(v) for k, v in (field.split('=') for field in line.split()[3:])}
            assert q['requests'] == count and not q['cancelled'] and not q['unmatched']
            if mode == 'sort-proof':
                hits = 3 if enabled == '1' else 0
                assert q['proof_metadata'] == hits and q['decodes'] == q['proof_runtime'] == 3 - hits
                assert q['native'] == 3 and not q['invocations']
            else:
                if mode == 'sort-effects':
                    assert q['unsupported' if enabled == '1' else 'metadata_off'] == count
                assert q['proof_guest'] == q['decodes'] == q['completed'] == count
                assert q['invocations'] == q['returns'] == 5 * count
                assert report['current']['args'][:2] == [0x8D19B, 5]
            if mode in dispatch:
                assert 'ARM_STATIC_OWNER admitted=1' in p.stderr and not q['native']
                lines = p.stderr.splitlines()
                summary, = [s for s in lines if s.startswith('ARM_CHECKED_SUMMARY ')]
                owner = dict(field.split('=') for field in summary.split()[1:])
                cpu, = [json.loads(s.removeprefix('FEX_STATS ')) for s in lines if s.startswith('FEX_STATS ')]
                work = cpu['native_instructions'] + cpu['fallback_instructions']
                if baseline is None:
                    baseline = worker, work, int(owner['entries']), int(owner['native_charges'])
                reference, total, entries, charges = baseline
                assert worker == reference and work == total
                # Each compiled comparator retires its 13 instructions in one entry.
                assert int(owner['entries']) == entries + dispatch[mode]
                assert int(owner['native_charges']) == charges + 13 * dispatch[mode]
                assert report['worker_lifecycle'][0]['dispatches'] == 4 + 6 * count
        assert all(state == states[0] for state in states[1:])

    with ThreadPoolExecutor(max_workers=2) as pool:
        first, other = pool.map(prepare, [a, a])
    assert first[0] == other[0] and (first[1] or other[1])
    initial = compare(first[0], a)
    second, _ = prepare(b)
    assert first[0] != second
    compare(second, b)
    warm, hit = prepare(a)
    assert hit and warm == first[0]
    replay = run(warm, a)
    assert replay == initial
    run(warm, b, mismatch=True)
    run(warm, b, mismatch=True, explicit=False)
    # Damage only the generated synthetic entry. Rebuild it before checking reuse.
    first[0].with_name('manifest.json').write_bytes(b'\xff')
    assert prepare(a) == (first[0], False)
    assert prepare(a) == (first[0], True)
    # Verify a second immutable RX identity without executing an application.
    # The generated module's single RET needs an entry, but no graph of its own.
    from native_libraries import callback_image, library
    app = folder / 'multi'
    (app / 'sce_sys').mkdir(parents=True)
    (app / 'sce_sys/param.json').write_text('{}')
    main = callback_image('guest', 'guest')
    main[512:516] = bytes.fromhex('90 eb 00 c3')
    (app / 'eboot.bin').write_bytes(main)
    prx = app / 'Media/Modules/guest.prx'
    prx.parent.mkdir(parents=True)
    # Two NOPs before the library's RET require independent resume data
    # in the same signed worker as the main image. Leave byte 512 a gap.
    guest = library()
    guest[513:515] = b'\x90\x90'
    prx.write_bytes(guest)
    original, _ = prepare(app)
    assert prepare(app) == (original, True)
    changed = guest.copy()
    changed[512] ^= 1  # An uncompiled gap is also part of the library identity.
    prx.write_bytes(changed)
    assert prepare(app)[0] != original
    prx.write_bytes(guest)
    assert prepare(app) == (original, True)

    digest = hashlib.sha256((a / 'eboot.bin').read_bytes()).hexdigest()
    timed = dict(env, PS5_ARM_LAUNCH_TIMING='1')
    # EOF cancels the unused standby without preparing or executing an image.
    p = subprocess.run([*cmd, '--standby'], env=timed, input='', capture_output=True, text=True)
    assert p.returncode == 0 and not p.stdout and 'ARM_' not in p.stderr

    # Queue an immediate selection while the interpreter imports the compiler.
    stamp = time.monotonic_ns()
    request = json.dumps(dict(source=str(b), selected=digest, selection_ns=stamp, launch_ns=stamp))
    p = subprocess.run([*cmd, '--standby'], env=dict(timed, PS5_ARM_SPAWN_NS=str(stamp)),
                       input=request, capture_output=True, text=True, timeout=240)
    assert p.returncode == 1 and json.loads(p.stdout)['executed'] is False
    assert 'ARM_STATIC_OWNER ' not in p.stderr
    # Mismatched selection fails in extraction, before exec or admission.
    report, = [json.loads(s.partition(' ')[2]) for s in p.stderr.splitlines()
               if s.startswith('ARM_LAUNCH ')]
    assert report['selection_during_preload']
    assert report['spawn_to_ready_ms'] == report['launch_to_ready_wait_ms'] > 0
    assert report['launch_to_request_ms'] >= report['launch_to_ready_wait_ms']

    # Warm A must retire the same services. This fixture never flips.
    p = subprocess.run([*cmd, '--source', a, '--launch', '--execute-session', '--native-arm64',
                        '--validate-runtime'], env=dict(timed, PS5_SELECTED_EXECUTABLE_SHA256=digest),
                       capture_output=True, text=True, timeout=240)
    assert p.returncode == 1 and json.loads(p.stdout)['service_count'] == 14
    report, entry, owner = [json.loads(s.partition(' ')[2]) for s in p.stderr.splitlines()
                            if s.startswith(('ARM_PREBUILD ', 'ARM_LAUNCH '))]
    assert report['cache_hit']
    assert entry['selection_to_entry_ms'] >= report['selection_to_prepared_ms'] >= report['total_ms']
    assert owner['selection_to_admission_ms'] >= entry['selection_to_entry_ms'] >= entry['exec_ms']
    assert owner['entry_to_admission_ms'] >= owner['admission_ms'] > 0


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp:
        check(Path(sys.argv[1]), sys.argv[2], Path(tmp))
