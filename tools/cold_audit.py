"""Private provenance for a single path-only arm_prebuild child."""
from collections import Counter
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import resource
import sys
import tempfile
import time

import arm_prebuild as prebuild
import cold_commands
from cold_stages import Clock


def require(condition):
    if not condition:
        raise ValueError('invalid cold provenance')


def files(directory):
    """Never follow links or admit shared objects through hard links."""
    for path in directory.rglob('*'):
        if path.is_dir():
            prebuild.private(path)
        else:
            prebuild.private(path, directory=False)
            yield path


class Audit:
    def __init__(self, build, phase):
        self.build, self.phase = build, phase
        self.clock = Clock()
        self.artifacts = {}
        self.assembly_ns = 0
        self.invocations = []
        self.proof_batches = 0
        self.spawned = []
        self.signed = None
        # Check actual subprocess launches too, including on the warm path.
        sys.addaudithook(self.observe)

    def observe(self, event, args):
        if event == 'subprocess.Popen':
            self.spawned.append(list(map(str, args[1])))

    def extracted(self, stage, recipe):
        self.stage = stage
        self.recipe = recipe
        self.record('extract', files(stage))
        require(all(name in ('image', 'callbacks', 'tables', 'seeds') or
                    name.startswith('libraries/') for name in self.artifacts))

    def record(self, origin, paths):
        if origin == 'generate':
            self.generated_bytes = sum(p.stat().st_size for p in paths)
            self.cpp_bytes = sum(p.stat().st_size for p in paths if p.suffix in ('.hpp', '.inc'))
        for path in paths:
            name = str(path.relative_to(self.stage))
            require(name not in self.artifacts)
            self.artifacts[name] = dict(origin=origin, sha256=prebuild.digest(path))

    def generated(self, headers, assembly):
        require(self.phase == 'cold' and headers[0] == self.stage / 'program.hpp')
        # Reconstruct the complete private inventory, including files read
        # through #include and .incbin. Never discover link inputs by glob.
        require(all(h.name == 'resumes.hpp' or re.fullmatch(r'image[0-9]+[.]hpp', h.name)
                    for h in headers[1:]))
        expected = {*headers, self.stage / 'shared.hpp'}
        data = []
        for directory in dict.fromkeys(h.parent for h in headers[1:]):
            if directory != self.stage:
                expected.update(directory / name for name in
                                ('program.hpp', 'shared.hpp', 'spans.inc'))
            if directory == self.stage or (directory / 'spans.inc').stat().st_size:
                data.append(directory / 'span_data.s')
                expected.add(directory / 'spans.bin')
        for header in headers[1:]:
            if header.name == 'resumes.hpp':
                data.append(header.with_name('resume_data.s'))
                expected.update(header.with_name(name + '.bin') for name in ('sites', 'values', 'pages', 'chunks'))
        require(assembly == data)
        inputs = [p for p in files(self.stage) if str(p.relative_to(self.stage)) not in self.artifacts]
        # The entry object is emitted directly, without a compiler process.
        self.entries = self.stage / 'entries.o'
        require(set(inputs) == expected.union(data, [self.entries]))
        require(self.entries.stat().st_size > 0)
        self.record('generate', inputs)
        # Derive the owner's constexpr budget from emitted rows independently
        # of the generator's per-image receipts, including library fragments.
        self.span_count = 0
        for path in expected:
            if path == headers[0] or path.name == 'spans.inc':
                with path.open('rb') as rows:
                    self.span_count += sum(b'{ps5_spans_' in row for row in rows)
        sources = [*headers, *data]
        self.units = {p.with_suffix('.o'): p for p in sources}
        require(len(sources) == len(self.units))

    def compile(self, command, cwd):
        obj = Path(command[command.index('-o') + 1])
        source = self.units[obj]
        require(cwd == (source.parent if source.suffix == '.s' else self.build))
        effective = cold_commands.check_compile(self.recipe, command, source, span_count=self.span_count)
        require(not os.path.lexists(obj))
        start = time.monotonic_ns()
        prebuild.run(effective, cwd, 'static_compile_failed')
        if source.suffix == '.s':  # Serial after the C++ queue drains.
            self.assembly_ns += time.monotonic_ns() - start
        prebuild.private(obj, directory=False)
        require(obj.stat().st_size > 0)
        self.record('assemble' if source.suffix == '.s' else 'compile', [obj])
        self.invocations.append(effective)

    def link(self, command, cwd):
        require(cwd == self.build and not os.path.lexists(self.stage / 'ps5_live'))
        effective = cold_commands.check_link(self.recipe, command, [*self.units, self.entries], self.stage / 'ps5_live')
        # A miss is insufficient. Every object must have a producer in this
        # attempt, and its bytes must still match at the point of consumption.
        require(self.artifacts['entries.o']['origin'] == 'generate')
        for obj in self.units:
            require(self.artifacts[str(obj.relative_to(self.stage))]['origin'] in ('compile', 'assemble'))
        for name, row in self.artifacts.items():
            path = self.stage / name
            prebuild.private(path, directory=False)
            require(row['sha256'] == prebuild.digest(path))
        prebuild.run(effective, cwd, 'static_link_failed')
        self.invocations.append(effective)
        self.record('link', [self.stage / 'ps5_live'])

    def before_sign(self, worker):
        prebuild.private(worker, directory=False)
        require(worker == self.stage / 'ps5_live'
                and self.artifacts['ps5_live']['sha256'] == prebuild.digest(worker))

    def warm_hit(self):
        require(not self.clock.events)
        require({str(p.relative_to(self.stage)) for p in files(self.stage)} == self.artifacts.keys())

    def finish(self, worker):
        warm = self.phase == 'warm'
        require(warm == (self.signed is None) == (not self.invocations))
        extractor = str(self.build / 'ps5_native_text')
        proof = [extractor, '--prove-comparators']
        inspect, = [cmd for cmd in self.spawned if cmd[0] == extractor and cmd != proof]
        expected = [inspect, [prebuild.CODESIGN, '--verify', '--strict',
                              str(worker if warm else self.stage / 'ps5_live')]]
        if not warm:
            require(self.artifacts['ps5_live']['origin'] == 'link'
                    and len(self.invocations) == len(self.units) + 1)
            expected.extend([proof] * self.proof_batches)
            expected.extend([['/usr/bin/vm_stat'], *self.invocations,
                             [prebuild.CODESIGN, '--force', '--sign', '-', '--options', 'runtime',
                              '--entitlements', str(prebuild.ROOT / 'experiments/cpu/entitlements.plist'),
                              str(self.stage / 'ps5_live')]])
        require(Counter(map(tuple, expected)) == Counter(map(tuple, self.spawned)))
        receipt = dict(events=self.clock.finish(), inputs=self.artifacts, commands=self.spawned,
                       signed_sha256=self.signed)
        if not warm:
            # Darwin reports bytes. Child maxrss is a single-process high
            # water mark, distinct from the sampled simultaneous footprint.
            receipt['production'] = dict(
                generated_bytes=self.generated_bytes, cpp_bytes=self.cpp_bytes,
                assembly_ns=self.assembly_ns, worker_bytes=worker.stat().st_size,
                peak_rss_bytes=max(resource.getrusage(who).ru_maxrss for who in
                                   (resource.RUSAGE_SELF, resource.RUSAGE_CHILDREN)))
        with (self.build / (self.phase + '.json')).open('x') as stream:
            json.dump(receipt, stream)


def expected_key(build, source, env, lease, identity, receipt):
    """Re-extract into an unrelated empty directory without consulting the cache."""
    with tempfile.TemporaryDirectory(dir=build.parent) as tmp:
        stage = Path(tmp)
        image = stage / 'image'
        run = subprocess.run([build / 'ps5_native_text', source, image,
                              '--callbacks', stage / 'callbacks', '--tables', stage / 'tables',
                              '--seeds', stage / 'seeds', '--libraries', stage / 'libraries'],
                             cwd=build, env=env, pass_fds=(lease.fileno(),), capture_output=True, check=True)
        base, entry = map(int, run.stdout.split())
        libraries = prebuild.read_libraries(stage / 'libraries', base, image.stat().st_size)
        extracted = {str(p.relative_to(stage)): prebuild.digest(p) for p in files(stage)}
        require(extracted == {name: row['sha256'] for name, row in receipt['inputs'].items()
                              if row['origin'] == 'extract'})
        inputs = [identity, base, entry, *(extracted[k] for k in ('image', 'callbacks', 'tables', 'seeds'))]
        if libraries:
            inputs.append([image.identity() for image in libraries])
        return hashlib.sha256(json.dumps(inputs).encode()).hexdigest()


def verify(build, key, stdout, signed):
    """Prove publication and strict signature independently of prebuild.valid()."""
    cache = build / '.arm-static'
    slot = cache / key
    worker, manifest = slot / 'ps5_live', slot / 'manifest.json'
    require(stdout == str(worker) + '\n')
    for path in (build, cache, slot):
        prebuild.private(path)
    require(set(cache.iterdir()) == {slot, cache / (key + '.lock')})
    require(set(slot.iterdir()) == {worker, manifest})
    for path in (worker, manifest, cache / (key + '.lock')):
        prebuild.private(path, directory=False)
    info = worker.stat()
    require(info.st_mode & 0o7777 == 0o700 and info.st_size > 0)
    require(manifest.stat().st_size <= 512 and manifest.stat().st_mode & 0o7777 == 0o600)
    require(manifest.read_bytes() == json.dumps(dict(key=key, sha256=signed)).encode())
    require(signed == prebuild.digest(worker))
    prebuild.run([prebuild.CODESIGN, '--verify', '--strict', worker], slot, 'invalid signature')
    return dict(key=key, path=str(worker), sha256=signed, device=info.st_dev, inode=info.st_ino,
                mtime_ns=info.st_mtime_ns, ctime_ns=info.st_ctime_ns)
