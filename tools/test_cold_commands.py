"""Synthetic private Release recipes. No Apple tools or guest input required."""
import json
from pathlib import Path
import shlex
import tempfile
import unittest
from unittest.mock import patch

import cold_commands as audit


class Commands(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name).resolve()
        self.build = b = root / 'build'
        self.attempt = root / 'private'
        sdk, unicorn, fex = root / 'SDK', b / 'deps/unicorn', root / 'FEX'
        tool = patch.object(audit, 'tool', side_effect=lambda *args:
                            '/usr/bin/clang++' if '--find' in args else str(sdk))
        tool.start()
        self.addCleanup(tool.stop)
        for name in ('include/FEXCore', 'include/ankerl', 'include/fmt', 'generated/FEXCore'):
            (fex / name).mkdir(parents=True)
        (fex / 'source').mkdir()
        (fex / 'source/sub.h').touch()
        (fex / 'include/FEXCore').rmdir()
        (fex / 'include/FEXCore').symlink_to('../source')
        (unicorn / 'include/unicorn').mkdir(parents=True)
        uc, core = unicorn / 'lib/libunicorn.a', fex / 'lib/libFEXCore.a'
        for obj in (*audit.OBJECTS, *audit.ARCHIVES, 'ps5run', 'ps5_live', 'ps5_native_text',
                    uc, core, 'recovered.o', 'recovered.a', 'stale.pch'):
            path = b / obj
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b'!<arch>\n')
        zlib = sdk / 'usr/lib/libz.tbd'
        self.cache = b / 'CMakeCache.txt'
        self.cache.write_text(f"""CMAKE_BUILD_TYPE:STRING=Release
CMAKE_GENERATOR:INTERNAL=Unix Makefiles
CMAKE_CXX_COMPILER:FILEPATH=/usr/bin/c++
PS5_ARM_STATIC_LAUNCH:BOOL=ON
PS5_CPU_AUTO_PGO:BOOL=OFF
CPU_LIBRARY:FILEPATH={uc}
FEX_ROOT:PATH={fex}
ZLIB_LIBRARY_RELEASE:FILEPATH={zlib}
""")
        self.macro = f'-DPS5_ARM_NATIVE_HEADER="{audit.SOURCE.with_name("static_unbound.hpp")}"'
        (b / 'release.rsp').write_text('@opt.rsp -DNDEBUG')
        (b / 'opt.rsp').write_text('-O3')
        cc = ['/usr/bin/c++', '-DPS5_ARM_FIXED_PAGES', self.macro, '-DPS5_ARM_SERVICE_RESUME',
              '-DPS5_FEXCORE', '-DPS5_FEX_CHECKED_IR', '-DPS5_TRACE_SCOPED_MAP=0',
              f'-I{audit.ROOT}/include', f'-I{unicorn}/include', '-isystem', f'{fex}/include',
              '-isystem', f'{fex}/generated', '@release.rsp', '-std=c++20', '-isysroot', str(sdk),
              '-o', 'CMakeFiles/ps5_cpu.dir/src/cpu/arm_native.cpp.o', '-c', str(audit.SOURCE)]
        owner = dict(directory=str(b), file=str(audit.SOURCE), command=shlex.join(cc))
        (b / 'compile_commands.json').write_text(json.dumps([owner]))
        self.link = ['/usr/bin/c++', '-O3', '-DNDEBUG', *audit.OBJECTS, '-o', 'ps5_live',
                     *audit.ARCHIVES, str(uc.relative_to(b)), str(core), str(zlib), '-framework', 'Metal']
        (b / audit.LINK).write_text(shlex.join(self.link))

    def test_private_commands(self):
        files = audit.generic_inputs(self.build)
        self.assertIn(Path('deps/fex/include/FEXCore/sub.h'), files.values())
        self.assertFalse({'recovered.o', 'recovered.a', 'stale.pch'} & {p.name for p in files})
        (self.attempt / audit.LINK.parent).mkdir(parents=True)
        approved = audit.relocate(self.build, self.attempt)
        cc, link, macro = approved
        self.assertIn('--no-default-config', cc)
        self.assertIn('-O3', cc)
        self.assertNotIn('@release.rsp', cc)
        objects = []
        for name in ('program.hpp', 'image0.hpp', 'resumes.hpp', 'span_data.s', 'resume_data.s'):
            header = self.attempt / name
            obj = header.with_suffix('.o')
            command = cc.copy()
            command[cc.index('-o') + 1] = str(obj)
            if name.endswith('.s'):
                command[cc.index(macro)] = '-Qunused-arguments'
                command[-1] = name
            else:
                command[cc.index(macro)] = f'-DPS5_ARM_NATIVE_HEADER="{header}"'
            self.assertEqual(audit.check_compile(approved, command, header), command)
            with self.assertRaises(ValueError):
                audit.check_compile(approved, command + ['-O0'], header)
            with self.assertRaises(ValueError):
                audit.check_compile(approved, command + ['-fconstexpr-steps=1280000'], header)
            objects.append(obj)
        worker = self.attempt / 'ps5_live'
        i = link.index('-o')
        flags = ['-Wl,-segprot,__PS5_RESUME,r,r']
        command = [*link[:i], *map(str, objects), *flags, '-o', str(worker), *link[i+2:]]
        self.assertEqual(audit.check_link(approved, command, objects, worker), command)
        for invalid in ([], flags * 2, ['-Wl,-segprot,__PS5_RESUME,rw,rw'],
                        ['-Wl,-segprot,__PS5_RESUME,rx,rx'], [*flags, '-Wl,-no_fixup_chains']):
            changed = [*link[:i], *map(str, objects), *invalid, '-o', str(worker), *link[i+2:]]
            with self.subTest(flags=invalid), self.assertRaises(ValueError):
                audit.check_link(approved, changed, objects, worker)
        without = [o for o in objects if o.name != 'resume_data.o']
        plain = [*link[:i], *map(str, without), '-o', str(worker), *link[i+2:]]
        self.assertEqual(audit.check_link(approved, plain, without, worker), plain)
        extra = [*link[:i], *map(str, without), *flags, '-o', str(worker), *link[i+2:]]
        with self.assertRaises(ValueError):
            audit.check_link(approved, extra, without, worker)
        command[i] = 'recovered.o'
        with self.assertRaises(ValueError):
            audit.check_link(approved, command, objects, worker)

    def test_response_overrides_and_pass_controls(self):
        for flags in ('-O0', '-O3 -O2', '-O3 -Xclang -disable-llvm-passes',
                      '-O3 -mllvm -disable-loop-unrolling', '-O3 -fno-vectorize',
                      '-O3 -Xarch_arm64 -Os', '-O3 -fcas-path=cache', '@release.rsp'):
            (self.build / 'opt.rsp').write_text(flags)
            with self.subTest(flags=flags), self.assertRaises(ValueError):
                audit.generic_inputs(self.build)

    def test_security_framework(self):
        path = self.build / audit.LINK
        path.write_text(shlex.join(self.link + ['-framework', 'Security']))
        _, _, link = audit.release(self.build, self.attempt)
        self.assertEqual(link[-2:], ['-framework', 'Security'])

        for args in (['-framework', 'Unknown'], ['-framework', 'Security.framework'],
                     ['-framework'], ['-framework', '-framework', 'Security'],
                     ['Security'], ['-Wl,-framework,Security']):
            path.write_text(shlex.join(self.link + args))
            with self.subTest(args=args), self.assertRaises(ValueError):
                audit.generic_inputs(self.build)

    def test_hidden_link_inputs(self):
        for arg in ('recovered.o', 'recovered.a', '-Wl,-force_load,recovered.a'):
            (self.build / audit.LINK).write_text(shlex.join(self.link + [arg]))
            with self.subTest(arg=arg), self.assertRaises(ValueError):
                audit.generic_inputs(self.build)

    def test_archive_members_preserve_order_even_for_duplicate_names(self):
        path = self.build / 'libps5_cpu.a'
        with path.open('ab') as stream:
            for payload in (b'1234', b'5678'):
                stream.write(b'#1/8'.ljust(48) + b'12'.ljust(10) + bytes([96, 10]) + b'obj.o\0\0\0' + payload)
        first, second = audit.members(path)
        self.assertEqual(first['name'], second['name'])
        self.assertNotEqual(first['sha256'], second['sha256'])

    def test_thin_archive(self):
        (self.build / 'libps5_cpu.a').write_bytes(b'!<thin>\n')
        with self.assertRaises(ValueError):
            audit.generic_inputs(self.build)

    def test_launcher_and_configuration(self):
        cache = self.cache.read_text()
        for edit in (cache.replace('Release', 'Debug'), cache.replace('/usr/bin/c++', '/tmp/c++'),
                     cache + 'CMAKE_CXX_COMPILER_LAUNCHER:STRING=ccache\n'):
            self.cache.write_text(edit)
            with self.assertRaises(ValueError):
                audit.generic_inputs(self.build)


if __name__ == '__main__':
    unittest.main()
