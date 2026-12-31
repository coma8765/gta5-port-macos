"""Link the production owner tables on synthetic images and read the C++ view."""
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools'))
import arm_native
import arm_prebuild as pre
from arm_static import discover


# Nothing calls a guest block. The real owner header supplies the typed table.
PROBE = r"""
#include "arm_native.hpp"
#include <cstdio>
namespace ps5::cpu::arm_native {
#include "program.hpp"
}
int main() {
    using namespace ps5::cpu::arm_native;
    constexpr Program program{spans, {}};
    // Check binding independently of byte equality across images.
    constexpr const uint8_t* expected[] = {PAYLOAD_POINTERS};
    if (program.text.size() != std::size(expected)) return 1;
    size_t index = 0;
    for (auto [pc, bytes] : program.text) {
        if (bytes.data() != expected[index++]) return 2;
        std::printf("%llu %zu ", static_cast<unsigned long long>(pc), bytes.size());
        for (auto b : bytes) std::printf("%02x", unsigned(b));
        std::puts("");
    }
}
"""


class LinkedSpans(unittest.TestCase):
    def generate(self, images):
        tmp = TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        libraries, self.expected = [], []
        for index, (base, raw) in enumerate(images):
            directory = root / 'libraries' / str(index) if index else root
            directory.mkdir(parents=True, exist_ok=True)
            rx, callbacks, tables, seeds = [directory / n for n in ('image', 'callbacks', 'tables', 'seeds')]
            rx.write_bytes(raw)
            callbacks.touch()
            tables.touch()
            seeds.write_text('elf none\n')
            if index:
                libraries.append(pre.Library(base, base, 'a'*64, rx, callbacks, tables, seeds))
            rows = discover(raw, base, base)
            _, spans, _ = arm_native.inventory(rows, len(rows), allow_empty=bool(index))
            offset = 0
            for pc, data in spans:
                self.expected.append((pc, len(data), data.hex(), f'ps5_spans_{base}+{offset}'))
                offset += len(data)
        main = images[0][0]
        headers, payloads = pre.generate_images(root / 'program.hpp', root / 'image', main, main,
                                                False, (), {}, libraries)
        for path in root.rglob('program.hpp'):
            self.assertNotIn('static constexpr uint8_t', path.read_text())
        return root, headers, payloads

    def check_link(self, images):
        root, headers, payloads = self.generate(images)
        sources = pre.assembly_sources(headers, payloads)
        pre.verify_spans(payloads)
        sdk = subprocess.check_output(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip()
        compiler = ['/usr/bin/c++', '-isysroot', sdk]
        objects = []
        for source in sources:
            obj = source.with_suffix('.o')
            subprocess.run([*compiler, '-c', source.name, '-o', obj], cwd=source.parent, check=True)
            objects.append(obj)
        pointers = ', '.join(row[-1] for row in sorted(self.expected))
        (root / 'read.cpp').write_text(PROBE.replace('PAYLOAD_POINTERS', pointers))
        subprocess.run([*compiler, '-std=c++20', '-O3', '-I', ROOT / 'src/cpu', '-I', ROOT / 'include',
                        'read.cpp', *objects, '-o', 'read'], cwd=root, check=True)
        symbols = subprocess.check_output(['nm', '-m', root / 'read'], text=True).splitlines()
        for payload in payloads:
            line, = [s for s in symbols if s.endswith(' _' + payload.symbol)]
            self.assertIn('(__DATA_CONST,__const)', line)
            self.assertIn('non-external', line)
            payload.binary.unlink()
        rows = subprocess.check_output([root / 'read'], text=True).splitlines()
        self.assertEqual(rows, [f'{pc} {size} {data}' for pc, size, data, _ in sorted(self.expected)])
        return payloads

    def test_gaps_and_no_resume(self):
        payload, = self.check_link([(4096, bytes.fromhex('eb 02 cc cc c3'))])
        self.assertFalse((payload.directory / 'resumes.hpp').exists())
        self.assertEqual(payload.size, 3)

    def test_adjacent_reverse_dependencies_and_identical_bytes(self):
        # The last native library ends exactly where the previous one starts.
        raw = bytes.fromhex('90 c3')
        payloads = self.check_link([(8192, bytes.fromhex('90 eb 00 c3')), (4098, raw),
                                    (4096, raw), (4094, bytes.fromhex('0f 0b'))])
        self.assertEqual([p.base for p in payloads], [8192, 4098, 4096])

    def test_assembly_failure_never_publishes_partial_worker(self):
        with TemporaryDirectory() as tmp:
            build = Path(tmp)

            def run(command, cwd, reason):
                if reason == 'static_image_failed':
                    stage = command[2].parent
                    (stage / 'image').write_bytes(bytes.fromhex('eb 00 c3'))
                    for name in ('callbacks', 'tables'):
                        (stage / name).touch()
                    (stage / 'seeds').write_text('elf none\n')
                    (stage / 'libraries').mkdir(mode=0o700)
                    manifest = stage / 'libraries/manifest.json'
                    manifest.write_text('{"version":1,"libraries":[]}')
                    manifest.chmod(0o600)
                    return b'4096 4096'
                self.assertEqual(reason, 'static_compile_failed')
                if 'span_data.s' in command:
                    raise pre.Failure('failed assembly')

            recipe = (['c++', 'macro', '-o', 'out', '-c', str(ROOT / 'src/cpu/arm_native.cpp')], [], 'macro')
            with patch.object(pre, 'recipe', return_value=recipe), patch.object(pre, 'run', side_effect=run), \
                    patch.object(pre, 'fingerprint', return_value='fixture'), \
                    patch.object(pre, 'available_memory', return_value=0):
                with self.assertRaisesRegex(pre.Failure, 'failed assembly'):
                    pre.prepare(build, build / 'fixture', {})
            lock, = (build / '.arm-static').iterdir()
            self.assertEqual(lock.suffix, '.lock')

    def test_wrong_image_missing_duplicate_and_damaged_data(self):
        _, headers, payloads = self.generate([(8192, bytes.fromhex('eb 00 c3')), (4096, b'\xc3')])
        first, second = payloads
        for invalid in ([first], [first, first], [second, first], [first, second, first]):
            with self.assertRaises(pre.Failure):
                pre.assembly_sources(headers, invalid)
        for path, other in ((first.source, second.source), (first.binary, second.binary)):
            data = path.read_bytes()
            for replacement in (other.read_bytes(), data + data, data[:-1], bytes([data[0]^1]) + data[1:]):
                path.write_bytes(replacement)
                with self.assertRaises(pre.Failure):
                    pre.verify_spans(payloads)
            path.unlink()
            with self.assertRaises(FileNotFoundError):
                pre.verify_spans(payloads)
            path.write_bytes(data)
        pre.verify_spans(payloads)


if __name__ == '__main__':
    unittest.main()
