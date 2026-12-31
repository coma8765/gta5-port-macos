"""Private synthetic objects and publications, with no system compiler or signer."""
import json
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

import arm_prebuild as prebuild
import arm_spans
from cold_audit import Audit, verify


def write(path, data=b'fixture', mode=0o600):
    path.write_bytes(data)
    path.chmod(mode)
    return path


class Provenance(unittest.TestCase):
    def setUp(self):
        directory = TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.build = Path(directory.name)
        self.stage = self.build / 'stage'
        self.stage.mkdir(mode=0o700)
        for name in ('image', 'callbacks', 'tables', 'seeds'):
            write(self.stage / name)

    def attempt(self, phase):
        with patch('sys.addaudithook') as hook:
            audit = Audit(self.build, phase)
        hook.assert_called_once_with(audit.observe)
        recipe = (['c++', '-O3', 'macro', '-o', 'generic.o'], ['c++', '-o', 'ps5_live'], 'macro')
        audit.extracted(self.stage, recipe)
        return audit

    def cold(self):
        audit = self.attempt('cold')
        header = write(self.stage / 'program.hpp')
        obj = header.with_suffix('.o')
        write(self.stage / 'shared.hpp')
        write(self.stage / 'entries.o')
        audit.generated([header], [])
        return audit, obj, ['c++', '-O3', f'-DPS5_ARM_NATIVE_HEADER="{header}"', '-o', str(obj)]

    def test_span_inventory_and_assembly_provenance(self):
        audit = self.attempt('cold')
        headers = [write(self.stage / name) for name in ('program.hpp', 'image0.hpp')]
        write(self.stage / 'shared.hpp')
        source = write(self.stage / 'span_data.s')
        for assembly in ([], [source, source], [source]):
            with self.assertRaises(ValueError):
                audit.generated(headers, assembly)
        write(headers[0], b'static constexpr Span spans[] = {\n  {4096ULL, {ps5_spans_4096+0, 7}},\n};\n')
        binary = write(self.stage / 'spans.bin')
        extra = write(self.stage / 'unexpected.bin')
        with self.assertRaises(ValueError):
            audit.generated(headers, [source])
        extra.unlink()
        with self.assertRaises(ValueError):
            audit.generated(headers, [source])
        write(self.stage / 'entries.o')
        audit.generated(headers, [source])
        self.assertEqual(audit.span_count, 1)
        self.assertEqual(list(audit.units.values()), [*headers, source])
        obj = source.with_suffix('.o')
        audit.recipe[0].extend(['-c', str(prebuild.ROOT / 'src/cpu/arm_native.cpp')])
        cmd = ['c++', '-O3', '-Qunused-arguments', '-o', str(obj), '-c', source.name]
        with self.assertRaises(ValueError):
            audit.compile(cmd, self.build)
        with patch.object(prebuild, 'run', side_effect=lambda *_: write(obj)):
            audit.compile(cmd, self.stage)
        self.assertEqual(audit.artifacts[obj.name]['origin'], 'assemble')
        self.assertEqual(audit.artifacts[binary.name]['origin'], 'generate')

    def test_combined_owner_budget_counts_every_image(self):
        audit = self.attempt('cold')
        headers = [write(self.stage / 'program.hpp')]
        write(self.stage / 'shared.hpp')
        write(self.stage / 'entries.o')
        payloads = []
        # Neither image alone requires a higher constexpr limit.
        for index, base in enumerate((4096, 65536)):
            directory = self.stage / str(index)
            directory.mkdir(mode=0o700)
            headers.append(write(directory / 'image0.hpp'))
            for name in ('program.hpp', 'shared.hpp'):
                write(directory / name)
            spans = [(base + j*2, b'X') for j in range(20000)]
            payload = arm_spans.write(directory, base, spans)
            payload.source.chmod(0o600)
            payload.binary.chmod(0o600)
            payloads.append(payload)
            rows = ''.join(f'  {{{pc}ULL, {{ps5_spans_{base}+{j}, 1}}}},\n' for j, (pc, _) in enumerate(spans))
            write(directory / 'spans.inc', rows.encode())
        generated = headers, payloads, prebuild.digest(self.stage / 'entries.o')
        audit.recipe[0].extend(['-c', str(prebuild.ROOT / 'src/cpu/arm_native.cpp')])

        def compile_only(command, cwd, reason):
            if reason == 'static_link_failed':
                raise prebuild.Failure('stop before link')
            write(Path(command[command.index('-o') + 1]))

        with patch.object(prebuild, 'generate_images', return_value=generated), \
                patch.object(prebuild, 'available_memory', return_value=0), \
                patch.object(prebuild, 'run', side_effect=compile_only), \
                self.assertRaisesRegex(prebuild.Failure, 'stop before link'):
            prebuild.compile_worker(self.build, audit.recipe, None, 4096, 4096, self.stage,
                                    dict(discovery_ms=0), seeds=(), frames=(), libraries=[], audit=audit)
        self.assertEqual(audit.span_count, 40000)
        self.assertIn('-fconstexpr-steps=1280000', audit.invocations[0])

    def test_cache_miss_still_requires_a_fresh_producer(self):
        audit, obj, compile_cmd = self.cold()
        link_cmd = ['c++', str(obj), str(self.stage / 'entries.o'), '-o', str(self.stage / 'ps5_live')]
        with patch.object(prebuild, 'run') as run:
            write(obj, b'recovered')
            with self.assertRaises(ValueError):
                audit.compile(compile_cmd, self.build)
            with self.assertRaises((KeyError, ValueError)):
                audit.link(link_cmd, self.build)
            run.assert_not_called()
            obj.unlink()
            run.side_effect = lambda cmd, *_: write(Path(cmd[-1]), b'compiled')
            audit.compile(compile_cmd, self.build)
            for artifact in (obj, obj.with_suffix('.hpp'), self.stage / 'entries.o'):
                original = artifact.read_bytes()
                write(artifact, b'substituted')
                with self.assertRaises(ValueError):
                    audit.link(link_cmd, self.build)
                write(artifact, original)
            run.assert_called_once()
            audit.link(link_cmd, self.build)
        self.assertEqual(audit.artifacts['ps5_live']['origin'], 'link')
        worker = self.stage / 'ps5_live'
        audit.before_sign(worker)
        write(worker, b'substitution before signing')
        with self.assertRaises(ValueError):
            audit.before_sign(worker)

    def test_signed_worker_without_link_producer(self):
        audit, obj, command = self.cold()
        with patch.object(prebuild, 'run', side_effect=lambda *_: write(obj)):
            audit.compile(command, self.build)
        worker = write(self.stage / 'ps5_live', b'recovered', 0o700)
        audit.signed = prebuild.digest(worker)
        audit.spawned = [[str(self.build / 'ps5_native_text')], ['/usr/bin/vm_stat'], command,
                         [prebuild.CODESIGN, '--force', '--sign', '-', '--options', 'runtime',
                          '--entitlements', str(prebuild.ROOT / 'experiments/cpu/entitlements.plist'),
                          str(worker)], [prebuild.CODESIGN, '--verify', '--strict', str(worker)]]
        with self.assertRaises((ValueError, KeyError)):
            audit.finish(worker)

    def test_warm_rejects_generation_and_undeclared_subprocesses(self):
        audit = self.attempt('warm')
        header = write(self.stage / 'program.hpp')
        with self.assertRaises(ValueError):
            audit.generated([header], [])
        header.unlink()
        worker = self.build / 'ps5_live'
        for argv in ([self.build / 'ps5_native_text'], [prebuild.CODESIGN, '--verify', '--strict', worker],
                     ['c++', '-O3', '-c', 'rebuild.cpp']):
            audit.observe('subprocess.Popen', (argv[0], argv, self.build, {}))
        with self.assertRaises(ValueError):
            audit.finish(worker)
        audit.spawned[-1] = [str(self.build / 'ps5_native_text'), '--prove-comparators']
        with self.assertRaises(ValueError):
            audit.finish(worker)
        audit.spawned.pop()
        audit.finish(worker)
        self.assertTrue((self.build / 'warm.json').is_file())


class Publication(unittest.TestCase):
    def setUp(self):
        directory = TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.build = Path(directory.name)
        self.key = 'a' * 64
        cache = self.build / '.arm-static'
        cache.mkdir(mode=0o700)
        write(cache / (self.key + '.lock'))
        slot = cache / self.key
        slot.mkdir(mode=0o700)
        self.worker = write(slot / 'ps5_live', mode=0o700)
        self.manifest = slot / 'manifest.json'
        self.signed = prebuild.digest(self.worker)
        self.publish(self.key)

    def publish(self, key):
        write(self.manifest, json.dumps(dict(key=key, sha256=prebuild.digest(self.worker))).encode())

    def verify(self):
        return verify(self.build, self.key, str(self.worker) + '\n', self.signed)

    @patch.object(prebuild, 'run')
    def test_path_stale_key_and_substituted_worker_with_matching_manifest(self, run):
        with self.assertRaises(ValueError):
            verify(self.build, self.key, 'ps5_live\n', self.signed)
        self.publish('b' * 64)
        with self.assertRaises(ValueError):
            self.verify()
        write(self.worker, b'replacement', 0o700)
        self.publish(self.key)
        with self.assertRaises(ValueError):
            self.verify()
        run.assert_not_called()

    @patch.object(prebuild, 'run')
    def test_private_executable_and_strict_independent_signature(self, run):
        for path, private in ((self.worker, 0o700), (self.manifest, 0o600)):
            path.chmod(private | 0o044)
            with self.assertRaises(prebuild.Failure):
                self.verify()
            path.chmod(private)
        run.assert_not_called()
        run.side_effect = prebuild.Failure('invalid signature')
        with self.assertRaises(prebuild.Failure):
            self.verify()
        run.assert_called_once_with([prebuild.CODESIGN, '--verify', '--strict', self.worker],
                                    self.worker.parent, 'invalid signature')
        run.side_effect = None
        self.assertEqual(self.verify()['sha256'], self.signed)


if __name__ == '__main__':
    unittest.main()
