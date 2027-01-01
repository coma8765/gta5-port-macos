"""Public fixtures for the owner clock, input freeze, verification order and ledger."""
import contextlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

import cold_benchmark as cold
import signed_workers as signed


def helper(warm=False):
    value = int(not warm)
    report = dict(cache_hit=warm, total_ms=7, extract_ms=1, emit_ms=value,
                  compile_ms=value, link_ms=value, sign_ms=value, discovery_ms=value, generation_ms=value,
                  owner_ms=value, compile_cpu_limit=12, compile_workers=2, compile_budget_mib=2048)
    stats = dict(decoded=10, lowered=9, capped=0, invalid=0, skipped=0, unsupported=0)
    log = 'ARM_STATIC ' + json.dumps(stats) + '\nARM_PREBUILD ' + json.dumps(report)
    return subprocess.CompletedProcess([], 0, 'private-worker\n', log)


class Owner(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.build = self.root / 'private'
        self.build.mkdir()
        self.source = self.root / 'source'
        self.source.write_bytes(b'fixture')
        self.env = {}
        self.report = {}
        self.lease = tempfile.TemporaryFile()
        self.addCleanup(self.lease.close)
        # Never touch the project lock in a fixture.
        self.mock(cold.bench, 'host_lock', return_value=contextlib.nullcontext(self.lease))

    def mock(self, module, name, **kwargs):
        manager = patch.object(module, name, **kwargs)
        self.addCleanup(manager.stop)
        return manager.start()

    def attempt(self):
        return cold.attempt(self.root / 'series', 'pathless', self.source, self.build)

    def measure(self):
        return cold.measure(self.build, self.source, self.env, self.lease, self.report)

    def clock(self):
        self.mock(cold.cold_host, 'monitor', return_value=contextlib.nullcontext({}))
        self.mock(cold.time, 'monotonic_ns', side_effect=[10, 9_000_010])
        info = dict(track='inspect', status='pass', executed=False, executable_sha256='a' * 64)
        inspection = subprocess.CompletedProcess([], 0, json.dumps(info), '')
        cold.save(self.build / 'cold.json', dict(production=dict(cpp_bytes=123), events=[
            [s, i * 10, i * 10 + 10] for i, s in enumerate(cold.cold_stages.STAGES, 2)]))
        return self.mock(cold, 'invoke', side_effect=[inspection, helper()])

    def test_inspect_pin_path_only_exit_and_helper_timer(self):
        calls = self.clock()
        self.measure()
        first, second = calls.call_args_list
        self.assertEqual(first.args[0], [self.build / 'ps5run', 'inspect', self.source, '--json'])
        self.assertEqual(second.args[0][-4:], ['--source', self.source, '--audit', 'cold'])
        self.assertNotIn('--launch', second.args[0])
        self.assertEqual(self.env['PS5_SELECTED_EXECUTABLE_SHA256'], 'a' * 64)
        self.assertEqual(self.report['outer_ns'], 9_000_000)
        self.assertEqual(self.report['helper']['total_ms'], 7)
        self.assertEqual(self.report['production']['cpp_bytes'], 123)
        self.assertEqual(self.report['production']['compile_workers'], 2)
        self.assertEqual(self.report['inventory']['lowered'], 9)
        self.assertEqual(sum(self.report['stages_ns'].values()), self.report['outer_ns'])
        self.assertNotIn('private', json.dumps(self.report))

    def test_nonzero_exit_even_after_printing_path(self):
        invoke = cold.invoke
        calls = self.clock()
        inspection = next(calls.side_effect)
        def run(command, *args):
            if command[1] == 'inspect':
                return inspection
            return invoke(['/bin/sh', '-c', 'echo private-worker; exit 1'], *args)
        calls.side_effect = run
        with self.assertRaises(subprocess.CalledProcessError):
            self.measure()
        self.assertNotIn('outer_ns', self.report)

    def fixture(self):
        self.mock(cold.cold_commands, 'generic_inputs', return_value={})
        self.mock(cold, 'stage', return_value=('identity', {}))
        self.mock(cold, 'environment', return_value={})
        self.mock(cold, 'freeze', return_value=dict(inputs=cold.snapshot(self.source), revision='test', sdk='test'))
        self.mock(cold, 'measure', return_value=('private-worker\n', dict(inputs={}, signed_sha256='a')))
        self.mock(cold.cold_audit, 'expected_key', return_value='expected')
        return self.mock(cold.cold_audit, 'verify', return_value=dict(sha256='a'))

    def test_changed_source_stops_before_warm_lookup(self):
        verify = self.fixture()
        self.source.write_bytes(b'changed')
        warm = self.mock(cold, 'prepare')
        self.assertEqual(self.attempt()['stage'], 'cold_verification')
        verify.assert_not_called()
        warm.assert_not_called()

    def test_independent_check_precedes_warm_rebuild(self):
        verify = self.fixture()
        def rebuild(*args):
            verify.assert_called_once()
            self.assertEqual(verify.call_args.args[1], 'expected')
            return helper(False)
        self.mock(cold, 'prepare', side_effect=rebuild)
        result = self.attempt()
        self.assertEqual((result['stage'], result['status']), ('warm_verification', 'invalid'))
        self.assertNotIn('private', json.dumps(result))

    def test_exact_limits_and_consecutive_attempts(self):
        self.assertTrue(cold.passes('animal-well', 40_000_000_000))
        self.assertFalse(cold.passes('animal-well', 40_000_000_001))
        def trial(folder, *args):
            baseline = folder.parent / 'freeze.json'
            if not baseline.exists():
                cold.save(baseline, dict(inputs='private'))
            cold.save(folder / 'generic.json', dict(freeze=cold.prebuild.digest(baseline)))
            args[-1].update(outer_ns=89_999_999_999)
        mock = self.mock(cold, 'trial', side_effect=trial)
        for n in (1, 2, 3):
            result = self.attempt()
            self.assertEqual(result['consecutive'], n)
            self.assertEqual(result['series_complete'], n == 3)
        limit = lambda *args: args[-1].update(outer_ns=90_000_000_000)
        for error, status in [(limit, 'over_limit'), (KeyboardInterrupt(), 'aborted'),
                              (ValueError('private'), 'invalid'), (SystemExit(cold.bench.BUSY), 'busy'),
                              (cold.cold_host.Contaminated({'contamination': ['load']}), 'contaminated')]:
            mock.side_effect = error
            result = self.attempt()
            self.assertEqual((result['status'], result['consecutive']), (status, 0))
            self.assertNotIn('private', json.dumps(result))
            mock.side_effect = trial
            self.assertEqual(self.attempt()['consecutive'], 1)
        (self.root / 'series/000014').mkdir(mode=0o700)  # hard interruption
        self.assertEqual(self.attempt()['consecutive'], 1)
        (self.root / 'series/freeze.json').write_text('{}')
        self.assertEqual(self.attempt()['consecutive'], 1)

    def test_cache_environment_is_not_inherited(self):
        with patch.dict(os.environ, CCC_OVERRIDE_OPTIONS='x-O3 +-O0', CCACHE_DIR='private',
                        CPATH='/private', DYLD_INSERT_LIBRARIES='private', CXXFLAGS='-O0'):
            env = cold.environment(self.root)
        self.assertEqual(env['CCACHE_DISABLE'], '1')
        self.assertFalse({'CCC_OVERRIDE_OPTIONS', 'CCACHE_DIR', 'CPATH',
                          'DYLD_INSERT_LIBRARIES', 'CXXFLAGS'} & env.keys())


class SignedComparison(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.source = Path(self.temp.name) / 'fixture'
        self.source.write_bytes(b'fixture')
        self.inputs = dict(selected='private', inputs=cold.snapshot(self.source), profile='pathless')

    def test_reject_invalid_reuse_and_recovered_object(self):
        image = dict(origin='extract')
        cold_rows = dict(image=image, **{'program.o': dict(origin='compile'),
                                       'image0.o': dict(origin='compile'), 'ps5_live': dict(origin='link')})
        commands = [['c++', '--no-default-config', '-O3', '-o', 'stage/' + name]
                    for name in ('image0.o', 'program.o', 'ps5_live')]
        receipt = dict(inputs=cold_rows, commands=commands)
        reuse = dict(inputs=dict(image=image), signed_sha256=None, commands=[
            ['ps5_native_text'], [cold.prebuild.CODESIGN, '--verify', '--strict', 'worker']])
        report = dict(helper=dict(cache_hit=False), warm=dict(cache_hit=True, emit_ms=0, compile_ms=0,
                                                             link_ms=0, sign_ms=0))
        self.assertEqual(set(signed.producers(report, receipt, reuse)), {'image', 'image0.o'})
        for wrong in (dict(cache_hit=False), dict(compile_ms=1)):
            with self.assertRaises(ValueError):
                signed.producers(dict(report, warm=report['warm'] | wrong), receipt, reuse)
        for wrong in (dict(inputs={}), dict(signed_sha256='changed'), dict(commands=[])):
            with self.assertRaises(ValueError):
                signed.producers(report, receipt, reuse | wrong)
        with self.assertRaises(ValueError):
            signed.producers(report, dict(receipt, commands=commands[1:]), reuse)

        for obj in ('library/span_data.o', 'entries.o', 'spans.o'):
            with self.assertRaises(ValueError):
                signed.producers(report, dict(receipt, inputs=cold_rows | {obj: dict(origin='recover')}), reuse)

        direct = {'spans.o': dict(origin='generate'), 'entries.o': dict(origin='generate')}
        rows = cold_rows | direct
        tail = ['stage/spans.o', 'stage/image0.o', 'stage/entries.o']

        def linked(objects):
            link = [*commands[-1][:-2], 'stage/program.o', *objects, *commands[-1][-2:]]
            return dict(inputs=rows, commands=[*commands[:-1], link])
        self.assertEqual(set(signed.producers(report, linked(tail), reuse)), {'image', 'image0.o'})
        for invalid in (tail[::-1], tail[:2], tail[1:], [tail[1], tail[0], tail[2]]):
            with self.assertRaises(ValueError):
                signed.producers(report, linked(invalid), reuse)

    def test_descriptor_link_protections_follow_audited_resume_objects(self):
        image = dict(origin='extract')
        reuse = dict(inputs=dict(image=image), signed_sha256=None, commands=[
            ['ps5_native_text'], [cold.prebuild.CODESIGN, '--verify', '--strict', 'worker']])
        report = dict(helper=dict(cache_hit=False), warm=dict(cache_hit=True, emit_ms=0, compile_ms=0,
                                                             link_ms=0, sign_ms=0))
        prefix = ['c++', '--no-default-config', '-O3']
        build = self.source.parent / 'build'
        recipe = build / cold.cold_commands.LINK
        recipe.parent.mkdir(parents=True)
        recipe.write_text(' '.join([*prefix, '-o', 'ps5_live', 'libps5_cpu.a']))
        cold.save(build.parent / 'generic.json', dict(files={str(cold.cold_commands.LINK): cold.prebuild.digest(recipe)}))
        readonly = '-Wl,-segprot,__PS5_RESUME,r,r'
        for resumes in ([], ['resume_data.o'], ['0/resume_data.o', '2/resume_data.o']):
            rows = dict(image=image, **{'program.o': dict(origin='compile'), 'spans.o': dict(origin='generate'),
                                       'entries.o': dict(origin='generate'), 'ps5_live': dict(origin='link')})
            rows.update({name: dict(origin='assemble') for name in resumes})
            commands = [[*prefix, '-o', 'stage/' + name] for name in ['program.o', *resumes]]
            objects = ['stage/' + name for name in ['program.o', 'spans.o', *resumes, 'entries.o']]

            def verify(inputs, flags, folder):
                link = [*prefix, *inputs, *flags, '-o', 'stage/ps5_live', 'libps5_cpu.a']
                receipt = dict(inputs=rows, commands=[*commands, link])
                signed.producers(report, receipt, reuse, build=folder)

            # One read-only segment covers all images with resume data.
            flags = [readonly] if resumes else []
            self.assertEqual(cold.prebuild.resume_link_flags(list(map(Path, objects))), flags)
            for folder in (None, build):
                verify(objects, flags, folder)
                for wrong in ([] if flags else [readonly], [readonly, readonly],
                              ['-Wl,-segprot,__PS5_RESUME,rw,rw'], ['-Wl,-segprot,__PS5_RESUME,rx,rx'],
                              ['-Wl,-segprot,__DATA_CONST,r,r'], [*flags, '-Wl,-no_fixup_chains']):
                    with self.subTest(resumes=resumes, flags=wrong, build=folder), self.assertRaises(ValueError):
                        verify(objects, wrong, folder)
                for bad in (objects[:-1] + [readonly, objects[-1]], objects + [objects[-1]],
                            objects[:2] + ['stage/unknown.o'] + objects[2:], objects[:-2] + objects[-1:]):
                    with self.assertRaises(ValueError):
                        verify(bad, flags, folder)

        recipe.write_text(recipe.read_text() + ' ')
        with self.assertRaises(ValueError):
            verify(objects, flags, build)

    def test_only_span_migration_removes_exact_owner_budget(self):
        payloads = {'entries.o': 'same', 'span_data.o': 'same'}
        control = dict(evidence=self.inputs | dict(inventory=dict(decoded=10, lowered=9)),
                       worker=dict(path='a', inode=1), linked=True, descriptors=False, payloads=payloads,
                       steps=['-fconstexpr-steps=13140768'], revision='before')
        candidate = dict(control, worker=dict(path='b', inode=2), steps=[], descriptors=True, revision='after')
        counts = dict(entries=9, spans=410649)

        def compare(a, b):
            with patch.object(signed, 'audit', side_effect=[a, b]), \
                    patch.object(signed.linked_program, 'compare', return_value=counts.copy()) as inspect:
                self.assertEqual(signed.ready(None, None, self.source)[2]['checked'], 1)
                inspect.assert_called_once_with(Path('a'), Path('b'), linked_spans=True)

        compare(control, candidate)
        for wrong in (dict(steps=[]), dict(steps=['-fconstexpr-steps=0']), dict(linked=False),
                      dict(payloads=payloads | {'entries.o': 'changed'})):
            with self.assertRaises(ValueError):
                compare(control | wrong, candidate)
        for wrong in (dict(steps=control['steps']), dict(descriptors=False),
                      dict(evidence=self.inputs | dict(inventory=dict(decoded=11, lowered=9))),
                      dict(payloads=payloads | {'span_data.o': 'changed'})):
            with self.assertRaises(ValueError):
                compare(control, candidate | wrong)

    def test_matching_attempts_across_private_trees(self):
        def attempt(rev, linked):
            folder = self.source.parent / rev / '000001'
            build = folder / 'build'
            folder.mkdir(mode=0o700, parents=True)
            build.mkdir()
            sources = {f'/{rev}/{name}': 'same' for name in
                       ('tools/arm_prebuild.py', 'tools/arm_resume.py', 'src/cpu/arm_native.cpp')}
            deps = {f'/{rev}/{lib}': dict(path='deps/' + lib, sha256='same')
                    for lib in ('fex/lib/libFEXCore.a', 'unicorn/lib/libunicorn.a')}
            image = dict(origin='extract')
            rows = {'image': image, 'program.o': dict(origin='compile'), 'ps5_live': dict(origin='link')}
            if linked:
                sources[f'/{rev}/tools/arm_entries.py'] = 'new'
                rows['entries.o'] = dict(origin='generate')
            freeze = dict(self.inputs, revision=rev, compiler=sources, generic=deps, hardware={}, toolchain={},
                          sdk='sdk', python='python', policy={})
            cold.save(folder.parent / 'freeze.json', freeze)
            cold.save(folder / 'generic.json', dict(freeze=cold.prebuild.digest(folder.parent / 'freeze.json')))
            cold.save(folder / 'clock.json', dict(start_ns=1, stop_ns=3, selected='same'))
            cold.save(folder / 'result.json', dict(revision=rev, profile='pathless', stage='complete',
                status='over_limit', host=dict(contamination=[], samples=1), outer_ns=2, stages_ns=dict(total=2),
                inventory=dict(decoded=10, lowered=9, invalid=0, skipped=0, capped=0, unsupported=0),
                production=dict(compile_cpu_limit=12), helper=dict(cache_hit=False),
                warm=dict(cache_hit=True, emit_ms=0, compile_ms=0, link_ms=0, sign_ms=0)))
            cold.save(folder / 'worker.json', dict(key=rev, path=rev, inode=int(linked)))
            cold.save(build / 'cold.json', dict(inputs=rows, signed_sha256='signed', commands=[
                ['c++', '--no-default-config', '-O3', '-o', rev + '/' + name] for name in ('program.o', 'ps5_live')]))
            cold.save(build / 'warm.json', dict(inputs=dict(image=image), signed_sha256=None, commands=[
                ['ps5_native_text'], [cold.prebuild.CODESIGN, '--verify', '--strict', rev]]))
            return folder

        control, candidate = attempt('before', False), attempt('after', True)

        def verify(build, *args):
            return json.loads((build.parent / 'worker.json').read_bytes())

        with patch.object(cold.cold_audit, 'verify', side_effect=verify), \
                patch.object(signed.linked_program, 'compare', return_value=dict(entries=9)) as compare:
            self.assertEqual(signed.ready(control, candidate, self.source)[2]['checked'], 1)
            for file, key, change in [
                    (candidate / 'result.json', 'production', dict(compile_cpu_limit=6)),
                    (candidate / 'build/cold.json', 'commands', [['c++', '--no-default-config', '-O3',
                        '-fconstexpr-steps=13140768', '-o', 'after/program.o'],
                        ['c++', '--no-default-config', '-O3', '-o', 'after/ps5_live']])]:
                saved = json.loads(file.read_bytes())
                cold.save(file, saved | {key: change})
                with self.assertRaises(ValueError):
                    signed.ready(control, candidate, self.source)
                cold.save(file, saved)
            file = candidate.parent / 'freeze.json'
            frozen = json.loads(file.read_bytes())
            for group, key in [('compiler', '/after/tools/arm_resume.py'), ('generic', '/after/fex/lib/libFEXCore.a')]:
                changed = json.loads(json.dumps(frozen))
                if group == 'compiler':
                    changed[group][key] = 'other'
                else:
                    changed[group][key]['sha256'] = 'other'
                cold.save(file, changed)
                cold.save(candidate / 'generic.json', dict(freeze=cold.prebuild.digest(file)))
                with self.assertRaises(ValueError):
                    signed.ready(control, candidate, self.source)
            compare.assert_called_once()

    def test_draw_starts_after_flip_one(self):
        from test_static_benchmark import evidence
        info, lines = evidence()
        with patch.object(signed, 'FLIPS', 3):
            with self.assertRaises(ValueError):
                signed.draw(info, '\n'.join(lines))
            # A high-coverage run must still supply all runtime compilation counters.
            for i, line in enumerate(lines):
                if line.startswith('FEX_FRAME '):
                    fields = line.split()
                    fields[2:4] = [str(40 * int(fields[1]))] * 2
                    lines[i] = ' '.join(fields)
                if line.startswith('ARM_NATIVE '):
                    fields = line.split()
                    fields[8] = '0'
                    lines[i] = ' '.join(fields)
            log = '\n'.join(lines)
            with self.assertRaises(ValueError):
                signed.draw(info, log.replace('FEX_COMPILE 2', 'omitted 2'))
            self.assertEqual(signed.draw(info, log)['p95_ms'], 10)

    def test_order_and_qualification(self):
        record = dict(service_sequence='private', service_count=4_000_000)
        with patch.object(signed, 'launch', side_effect=[
                (record, dict(engine_ms=10 + i, runtime_blocks=1), i >= 2) for i in range(8)]) as launch:
            result = signed.series('AB', self.source, self.inputs, None, 3)
        self.assertEqual(''.join(call.args[0] for call in launch.call_args_list), 'BAABBAAB')
        self.assertEqual(len({call.args[4] for call in launch.call_args_list}), 1)
        self.assertEqual(len(result['pairs']), 3)
        self.assertEqual(result['pairs'][1][0]['engine_ms'], 15)
        self.assertNotIn('private', json.dumps(result))

    def test_equal_counts_with_different_order_or_state(self):
        row = dict(service_count=4_000_000, service_sequence='one', guest_state='state')
        for change in (dict(service_sequence='two'), dict(guest_state='other')):
            with patch.object(signed, 'launch', side_effect=[(row, {}, True), (row | change, {}, True)]), \
                    self.assertRaises(ValueError):
                signed.series('AB', self.source, self.inputs, None, 3)

    def test_packet_and_draw_are_separate(self):
        self.inputs['profile'] = 'animal-well'

        def launch(worker, source, selected, mode, seed, lease):
            if mode == 'packet':
                return dict(packet='private'), {}, False
            return None, dict(median_ms=1, p95_ms=2, first_flip_ms=10, runtime_blocks=0), True

        with patch.object(signed, 'launch', side_effect=launch) as run:
            result = signed.series('AB', self.source, self.inputs, None, 3)
        self.assertEqual([c.args[3] for c in run.call_args_list], ['packet'] * 4 + ['draw'] * 6)
        self.assertEqual(result['change_pct']['p95_ms'], 0)

    def test_reject_changed_packet_or_runtime_compilation(self):
        self.inputs['profile'] = 'animal-well'
        packet = (dict(packet='same'), {}, True)
        for runs in ([packet] * 3 + [(dict(packet='different'), {}, True)],
                     [packet] * 4 + [(None, dict(runtime_blocks=i), True) for i in (0, 1)]):
            with patch.object(signed, 'launch', side_effect=runs), self.assertRaises(ValueError):
                signed.series('AB', self.source, self.inputs, None, 3)

    def test_reject_cold_qualification_and_contamination(self):
        with patch.object(signed, 'launch', return_value=({}, {}, False)), self.assertRaises(ValueError):
            signed.series('AB', self.source, self.inputs, None, 3)
        with patch.object(signed, 'launch', side_effect=cold.cold_host.Contaminated({})), \
                self.assertRaises(cold.cold_host.Contaminated):
            signed.series('AB', self.source, self.inputs, None, 3)


if __name__ == '__main__':
    unittest.main()
