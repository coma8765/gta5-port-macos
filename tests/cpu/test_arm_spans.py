"""Link the production owner tables on synthetic images and read the C++ view."""
from pathlib import Path
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools'))
import arm_entries
import arm_native
import arm_object
import arm_prebuild as pre
import arm_spans
import linked_program
import native_graph
from arm_static import discover


# Use distinguishable typed stubs to check indirect calls through the linked owner.
PROBE = r"""
#include "arm_native.hpp"
#include <cstdio>
namespace ps5::cpu::arm_native {
#include "program.hpp"
[[gnu::used]] static constexpr Program programs[] = {{spans, entries}};
struct Machine {};
volatile unsigned called;
DEFINITIONS
}
int main() {
    using namespace ps5::cpu::arm_native;
    TABLE_CHECKS
    constexpr Program program{spans, entries};
    Machine machine{};
    constexpr unsigned target_ids[] = {TARGET_IDS};
    constexpr Entry rows[] = {EXPECTED_ROWS};
    if (program.code.size() != std::size(rows)) return 3;
    for (size_t i = 0; i < program.code.size(); ++i) {
        if (program.code[i].pc != rows[i].pc || program.code[i].run != rows[i].run) return 4;
        program.code[i].run(machine);
        if (called != target_ids[i]) return 5;
    }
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
        libraries, self.expected, self.rows = [], [], []
        self.heads = {}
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
            blocks, spans, _ = arm_native.inventory(rows, len(rows), allow_empty=bool(index))
            graphs = native_graph.select_static(blocks, spans, arm_native.continuations(blocks), base)
            compact = pre.compact_heads(blocks, graphs)
            self.heads[base] = [f'r{base}' if pc in compact else f'b{pc}' for pc in blocks]
            for head, seq in blocks.items():
                for i, *_ in seq:
                    target = f'r{base}' if head in compact or i.address != head else f'b{head}'
                    self.rows.append((i.address, target))
            offset = 0
            for pc, data in spans:
                self.expected.append((pc, len(data), data.hex(), f'ps5_spans_{base}+{offset}'))
                offset += len(data)
        main = images[0][0]
        headers, payloads, digests = pre.generate_images(
            root / 'program.hpp', root / 'image', main, main, False, (), {}, libraries)
        self.assertEqual(digests, {n: pre.digest(root / n) for n in ('spans.o', 'entries.o')})
        self.assertFalse(list(root.rglob('spans.inc')))
        self.assertEqual(sum(p.count for p in payloads), len(self.expected))
        self.assertFalse(list(root.rglob('entries.inc')))
        for path in root.rglob('program.hpp'):
            self.assertNotIn('static constexpr uint8_t', path.read_text())
            self.assertNotIn('Entry entries[]', path.read_text())
            self.assertNotIn('Span spans[]', path.read_text())
        return root, headers, payloads

    def check_resume_segment(self, worker, payloads, symbols):
        # Inspect the final executable, including both VM protection masks.
        data = worker.read_bytes()
        locate = linked_program.offsets(data)
        pos, protections, commands = 32, [], set()
        for _ in range(struct.unpack_from('<I', data, 16)[0]):
            command, size = struct.unpack_from('<II', data, pos)
            commands.add(command)
            if command == 0x19 and data[pos+8:pos+24].rstrip(b'\0') == b'__PS5_RESUME':
                protections.append(struct.unpack_from('<II', data, pos + 56))
            pos += size
        self.assertIn(0x80000034, commands)  # LC_DYLD_CHAINED_FIXUPS
        images = [p for p in payloads if (p.directory / 'resumes.hpp').exists()]
        self.assertEqual(protections, [(1, 1)] if images else [])
        for payload in images:
            for key in ('sites', 'values', 'pages', 'chunks'):
                line, = [s for s in symbols if s.endswith(f' _ps5_r{payload.base}_{key}')]
                self.assertIn('(__PS5_RESUME,__const)', line)
                expected = (payload.directory / f'{key}.bin').read_bytes() + b'\0'
                start = locate(int(line.split()[0], 16), len(expected))
                self.assertEqual(data[start:start+len(expected)], expected)

    def check_link(self, images, *, negatives=False, swap_libraries=False):
        root, headers, payloads = self.generate(images)
        sources = pre.assembly_sources(headers, payloads)
        pre.verify_spans(payloads)
        sdk = subprocess.check_output(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip()
        compiler = ['/usr/bin/c++', '-isysroot', sdk]
        objects = [root / 'spans.o']
        for source in sources:
            obj = source.with_suffix('.o')
            subprocess.run([*compiler, '-c', source.name, '-o', obj], cwd=source.parent, check=True)
            objects.append(obj)
        pointers = ', '.join(row[-1] for row in sorted(self.expected))
        rows = sorted(self.rows)
        targets = {name: i for i, name in enumerate(sorted({name for _, name in rows}), 1)}
        definitions = [f'PS5_ARM_BLOCK void {name}(Machine&) {{ called = {i}; }}'
                       for name, i in targets.items()]
        # Link the generated definition separately from its declaration.
        # The ordinary functions are replaced by the typed stubs above.
        tables, checks = [], []
        for payload in payloads:
            unit = (payload.directory / 'image0.hpp').read_text()
            steps = (payload.directory / 'image1.hpp').read_text()
            resume = payload.directory / 'resumes.hpp'
            if not resume.exists():
                self.assertNotIn('extern constexpr Block ', unit)
                self.assertNotIn('(*steps[]', steps)
                continue
            heads = self.heads[payload.base]
            symbol = f'ps5_r{payload.base}_heads'
            declaration = f'extern const Block {symbol}[{len(heads)}];'
            handler = resume.read_text()
            self.assertIn(declaration, handler)
            self.assertIn(f'static constexpr auto& heads = {symbol};', handler)
            self.assertNotIn('Block heads[]', handler)
            definitions.append(declaration)
            tables.append(f'#include "{payload.directory.relative_to(root)}/shared.hpp"')
            definition = unit[unit.index('extern constexpr Block '):]
            self.assertEqual(definition.splitlines(), [f'extern constexpr Block {symbol}[] = {{',
                                                       *(f'  {target},' for target in heads), '};'])
            tables.append(definition)
            for i, target in enumerate(heads):
                checks.append(f'if ({symbol}[{i}] != {target}) return 6;')

            # Resolve the ordinal used by each packed site to the matching
            # step function in this image, even for identical libraries.
            sites = (payload.directory / 'sites.bin').read_bytes()
            ordinals = {row[2] for row in struct.iter_unpack('<IIII', sites)}
            self.assertEqual(ordinals, set(range(len(ordinals))))
            ns = f'ps5_r{payload.base}_continuations'
            declaration = f'extern Block (*const steps[{len(ordinals)}])(Machine&, unsigned);'
            self.assertIn(f'namespace {ns} {{', handler)
            self.assertIn(declaration, handler)
            self.assertNotIn('(*steps[]', handler)
            tables.append(steps[steps.index(f'namespace {ns} {{'):])
            definitions.extend([f'namespace {ns} {{', declaration])
            for i in sorted(ordinals):
                self.assertIn(f'\nBlock step{i}(Machine& m, unsigned pos) {{', handler)
                definitions.append(f'Block step{i}(Machine&, unsigned) {{ return nullptr; }}')
                checks.append(f'if ({ns}::steps[{i}] != {ns}::step{i}) return 7;')
            definitions.append('}')
        if tables:
            (root / 'tables.cpp').write_text('#include "arm_native.hpp"\nnamespace ps5::cpu::arm_native {\n'
                                            + '\n'.join(tables) + '\n}\n')
            objects.insert(1, root / 'tables.cpp')
        expected = ', '.join(f'{{{pc}ULL, {name}}}' for pc, name in rows)
        source = PROBE.replace('PAYLOAD_POINTERS', pointers).replace('EXPECTED_ROWS', expected)
        source = source.replace('TABLE_CHECKS', '\n'.join(checks))
        source = source.replace('TARGET_IDS', ', '.join(str(targets[name]) for _, name in rows))
        (root / 'read.cpp').write_text(source.replace('DEFINITIONS', '\n'.join(definitions)))
        compile_args = [*compiler, '-std=c++20', '-O3', '-I', ROOT / 'src/cpu', '-I', ROOT / 'include']
        subprocess.run([*compile_args, '-c', 'read.cpp', '-o', 'read.o'], cwd=root, check=True)
        self.assertTrue(arm_spans.verify_layout(root / 'read.o'))
        objects.append(root / 'entries.o')
        link = [*compile_args, 'read.o', *objects, *pre.resume_link_flags(objects), '-o']
        subprocess.run([*link, 'read'], cwd=root, check=True)
        sections = subprocess.check_output(['otool', '-l', root / 'read'], text=True)
        self.assertNotIn('__mod_init_func', sections)
        self.assertNotIn('__ps5_span', sections)
        # Only the data object requests a handler here. Missing generated
        # definitions must fail to link even without a C++ reference.
        (root / 'missing.cpp').write_text('int main() {}')
        missing = subprocess.run([*compiler, 'missing.cpp', 'entries.o', '-o', 'missing'],
                                 cwd=root, capture_output=True, text=True)
        self.assertNotEqual(missing.returncode, 0)
        self.assertIn('Undefined symbols', missing.stderr)
        symbols = subprocess.check_output(['nm', '-m', root / 'read'], text=True).splitlines()
        self.check_resume_segment(root / 'read', payloads, symbols)
        for name in ('_ps5_entries', '_ps5_spans'):
            line, = [s for s in symbols if s.endswith(' ' + name)]
            self.assertIn('(__DATA_CONST,__const)', line)
            self.assertIn('non-external', line)
        for payload in payloads:
            line, = [s for s in symbols if s.endswith(' _' + payload.symbol)]
            self.assertIn('(__DATA_CONST,__const)', line)
            self.assertIn('non-external', line)
            payload.binary.unlink()
        rows = subprocess.check_output([root / 'read'], text=True).splitlines()
        self.assertEqual(rows, [f'{pc} {size} {data}' for pc, size, data, _ in sorted(self.expected)])
        # Independently link the expected C++ inventory, preserving the
        # production namespace and Program layout on both signed executables.
        def control(spans, entries):
            declarations = []
            for pc, size, data, _ in sorted(spans):
                declarations.append(f'static constexpr uint8_t data{pc}[] = {{' +
                                    ','.join(map(str, bytes.fromhex(data))) + '};')
            text = ','.join(f'{{{pc}ULL, data{pc}}}' for pc, *_ in sorted(spans))
            code = ','.join(f'{{{pc}ULL, {target}}}' for pc, target in entries)
            declarations.extend((f'static constexpr Span spans[] = {{{text}}};',
                                 f'static constexpr Entry entries[] = {{{code}}};'))
            program = ['#include "arm_native.hpp"', 'namespace ps5::cpu::arm_native {',
                       'struct Machine {};', 'volatile unsigned called;', *definitions, *declarations,
                       '[[gnu::used]] static constexpr Program programs[] = {{spans, entries}};',
                       '}', 'int main() {}']
            (root / 'control.cpp').write_text('\n'.join(program))
            subprocess.run([*compile_args, 'control.cpp', '-o', 'control'], cwd=root, check=True)
            return linked_program.compare(root / 'control', root / 'read', linked_spans=True)

        rows = sorted(self.rows)
        self.assertEqual(control(self.expected, rows), dict(
            spans=len(self.expected), span_bytes=sum(r[1] for r in self.expected), entries=len(rows)))
        if negatives:
            pc, size, data, ptr = self.expected[0]
            changed = [(pc, size, '00' + data[2:], ptr), *self.expected[1:]]
            self.assertNotEqual(changed, self.expected)
            with self.assertRaisesRegex(ValueError, 'differs at text'):
                control(changed, rows)
            with self.assertRaisesRegex(ValueError, 'differs at spans'):
                control(self.expected[:-1], rows)
            with self.assertRaisesRegex(ValueError, 'differs at text'):
                control([(pc + 1, size, data, ptr), *self.expected[1:]], rows)
            with self.assertRaisesRegex(ValueError, 'differs at span_bytes'):
                control([(pc, size - 1, data[:-2], ptr), *self.expected[1:]], rows)
            wrong = [(rows[0][0], rows[-1][1]), *rows[1:]]
            self.assertNotEqual(wrong, rows)
            with self.assertRaisesRegex(ValueError, 'differs at code'):
                control(self.expected, wrong)
            for bad in (rows[:-1], rows + [(rows[-1][0] + 1, rows[-1][1])]):
                with self.assertRaisesRegex(ValueError, 'differs at entries'):
                    control(self.expected, bad)
        if swap_libraries:
            # Swap the two identical library payloads. The byte digest is
            # unchanged, but the signed reader must reject both bindings.
            obj = root / 'spans.o'
            data = obj.read_bytes()
            a, b = [p.symbol.encode() for p in payloads[1:]]
            self.assertEqual(len(a), len(b))
            obj.write_bytes(data.replace(a, b'!'*len(a)).replace(b, a).replace(b'!'*len(a), b))
            subprocess.run([*link, 'swapped'], cwd=root, check=True)
            with self.assertRaises(ValueError):
                linked_program.inventory(root / 'swapped')
        return payloads

    def test_large_linked_span_table_and_layout_probe(self):
        count = 410_649
        with TemporaryDirectory() as tmp:
            root = Path(tmp)
            table = arm_spans.Table()
            table.add(root, 4096, count*2, [(4096 + 2*i, b'X') for i in range(count)])
            table.write(root / 'spans.o')
            sdk = subprocess.check_output(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip()
            compiler = ['/usr/bin/c++', '-isysroot', sdk]
            source = arm_spans.declaration(count)
            self.assertLess(len(source), 1024)
            (root / 'large.cpp').write_text('#include "arm_native.hpp"\nusing namespace ps5::cpu::arm_native;\n'
                + source + """
extern "C" const uint8_t ps5_spans_4096[];
int main() {
    for (size_t i = 0; i < std::size(spans); ++i) {
        if (spans[i].pc != 4096 + 2*i || spans[i].bytes.size() != 1 ||
            spans[i].bytes.data() != ps5_spans_4096 + i || spans[i].bytes[0] != 'X') return 1;
    }
}
""")
            subprocess.run([*compiler, '-std=c++20', '-O3', '-I', ROOT / 'src/cpu', '-I', ROOT / 'include',
                            '-c', 'large.cpp', '-o', 'large.o'], cwd=root, check=True)
            owner = root / 'large.o'
            self.assertTrue(arm_spans.verify_layout(owner))
            data = owner.read_bytes()
            probe = struct.pack('<3Q', 123, 3, 5)
            for wrong in (data.replace(probe, struct.pack('<3Q', 123, 5, 3)),
                          data.replace(b'_ps5_span_probe_bytes', b'_ps5_span_probe_other'),
                          data.replace(b'__ps5_span', b'__bad_span')):
                (root / 'wrong.o').write_bytes(wrong)
                self.assertFalse(arm_spans.verify_layout(root / 'wrong.o'))
            subprocess.run([*compiler, 'large.o', 'spans.o', 'span_data.s', '-o', 'read'], cwd=root, check=True)
            subprocess.run([root / 'read'], check=True)

    def test_span_bounds(self):
        for spans in ([], [(0, b'x')], [(1, b'')], [(2, b'xx')], [(2, b'x'), (1, b'x')],
                      [(1, b'xx'), (2, b'x')]):
            with TemporaryDirectory() as tmp, self.assertRaises(ValueError):
                arm_spans.Table().add(Path(tmp), 1, 2, spans)
        with TemporaryDirectory() as tmp, self.assertRaisesRegex(ValueError, 'overlapping span images'):
            root = Path(tmp)
            (root / 'other').mkdir()
            table = arm_spans.Table()
            table.add(root, 1, 2, [(1, b'x')])
            table.add(root / 'other', 2, 1, [(2, b'x')])
            table.write(root / 'spans.o')
        with self.assertRaises(ValueError):
            arm_object.prefix((1 << 31) // 24 + 1, 24, 2, 32)

    def test_gaps_and_no_resume(self):
        payload, = self.check_link([(4096, bytes.fromhex('eb 02 cc cc c3'))])
        self.assertFalse((payload.directory / 'resumes.hpp').exists())
        self.assertEqual(payload.size, 3)

    def test_adjacent_reverse_dependencies_and_identical_bytes(self):
        # The last native library ends exactly where the previous one starts.
        raw = bytes.fromhex('90 c3')
        payloads = self.check_link([(8192, bytes.fromhex('90 eb 00 c3')), (4098, raw),
                                    (4096, raw), (4094, bytes.fromhex('0f 0b'))], swap_libraries=True)
        self.assertEqual([p.base for p in payloads], [8192, 4098, 4096])

        self.assertIn((4096, 'r4096'), self.rows)
        self.assertIn((4097, 'r4096'), self.rows)
        self.assertIn((4098, 'r4098'), self.rows)
        self.assertIn((4099, 'r4098'), self.rows)

    def test_page_boundary_and_holes(self):
        self.check_link([(4095, bytes.fromhex('90 eb 02 cc cc c3'))], negatives=True)
        self.assertEqual(self.rows, [(4095, 'b4095'), (4096, 'r4095'), (4100, 'b4100')])

    def test_invalid_sites_and_object_extents(self):
        def block(*pcs):
            return [(arm_native.Instruction(pc, b'X', 'nop'),) for pc in pcs]
        for blocks in ({1: block(1, 1)}, {1: block(1, 2), 2: block(2)},
                       {1: block(2)}, {1: block(1, 3)}, {0: block(0)}):
            with self.assertRaises(ValueError):
                arm_entries.Table().add(1, 2, blocks, set())
        with self.assertRaises(ValueError):
            arm_entries.Table().add(1, 2, {1: block(1)}, {2})
        for count in (0, (1 << 27) + 1):
            with self.assertRaises(ValueError):
                arm_object.prefix(count, 16, 2, 16)
        table = arm_entries.Table()
        table.add(1, 2, {1: block(1)}, set())
        table.add(2, 1, {2: block(2)}, set())
        with TemporaryDirectory() as tmp, self.assertRaises(ValueError):
            table.write(Path(tmp) / 'entries.o')

    def test_callback_ordinals_and_duplicate_evidence(self):
        # The second instruction uses the shared resume entry. Repeated
        # sites must neither multiply records nor re-run the proof.
        base = 4096
        def prove(data, targets):
            self.assertEqual(targets, [1])
            return {1: 4}
        table = arm_entries.Table(prove)
        data = b'\x90\xc3'
        rows = [dict(pc=base+1, callbacks=[('qsort', 1, 0), ('qsort', 1, 1), ('bsearch', 1, 0),
                                          ('thread_create', 1, 0)])]
        table.collect_callbacks(base, data, rows)
        blocks = {base: [(arm_native.Instruction(base+i, b'X', 'nop'),) for i in range(2)]}
        table.add(base, len(data), blocks, set())
        self.assertEqual(list(table.callback_lines())[2:-1], [
            '  {1, 1, 0, Callback::Kind::bsearch, 4},',
            '  {1, 1, 0, Callback::Kind::qsort, 4},',
            '  {1, 1, 0, Callback::Kind::thread_create, 0},'])
        for fact in [('unknown', 1, 0), ('qsort', 0, 0), ('qsort', 1, 2), ('qsort', 2, 1),
                     ('qsort', -1, 1), ('qsort', True, 1)]:
            with self.assertRaises(ValueError):
                table.collect_callbacks(base, data, [dict(pc=base+1, callbacks=[fact])])

    def test_proof_and_format_invalidate_worker(self):
        with TemporaryDirectory() as directory:
            root = Path(directory)
            recipe = (['cc'], ['cc'], '')
            (root / 'src/cpu').mkdir(parents=True)
            (root / 'tools').mkdir()
            (root / 'experiments/cpu').mkdir(parents=True)
            for name in ('cc', 'ps5_native_text', 'ps5_live', 'experiments/cpu/entitlements.plist',
                         'src/cpu/arm_native.cpp', 'src/cpu/native_program.hpp', 'tools/arm_entries.py'):
                (root / name).touch()
            with patch.object(pre, 'ROOT', root):
                key = pre.fingerprint(root, recipe)
                for name in ('ps5_native_text', 'src/cpu/native_program.hpp', 'tools/arm_entries.py'):
                    (root / name).write_bytes(b'changed')
                    self.assertNotEqual(key, pre.fingerprint(root, recipe))
                    (root / name).write_bytes(b'')
                    self.assertEqual(key, pre.fingerprint(root, recipe))

    def test_build_failure_never_publishes_partial_worker(self):
        for failure in ('failed assembly', 'truncated', 'changed target', 'span target', 'span truncated', 'layout'):
            with self.subTest(failure=failure):
                self.check_failure(failure)

    def check_failure(self, failure):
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
                if failure == 'layout':
                    Path(command[command.index('-o') + 1]).write_bytes(b'invalid layout')
                    return
                if 'span_data.s' in command:
                    if failure == 'failed assembly':
                        raise pre.Failure(failure)
                    if failure.startswith('span'):
                        obj = cwd / 'spans.o'
                        data = obj.read_bytes()
                        obj.write_bytes(data[:-1] if failure == 'span truncated' else
                                        data.replace(b'_ps5_spans_4096', b'_ps5_spans_4097'))
                        return
                    obj = cwd / 'entries.o'
                    data = obj.read_bytes()
                    obj.write_bytes(data[:-1] if failure == 'truncated' else data.replace(b'b4096', b'b4098'))

            recipe = (['c++', 'macro', '-o', 'out', '-c', str(ROOT / 'src/cpu/arm_native.cpp')], [], 'macro')
            with patch.object(pre, 'recipe', return_value=recipe), patch.object(pre, 'run', side_effect=run), \
                    patch.object(pre, 'fingerprint', return_value='fixture'), \
                    patch.object(pre, 'available_memory', return_value=0):
                reason = failure if failure == 'failed assembly' else 'invalid_static_entries'
                if failure == 'layout':
                    reason = 'unsupported_static_span_layout'
                if failure.startswith('span'):
                    reason = 'invalid_static_spans'
                with self.assertRaisesRegex(pre.Failure, reason):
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
