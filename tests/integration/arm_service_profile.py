"""Check service PGO source properties with CMake only, without a compiler or SDK."""
from pathlib import Path
import subprocess
import tempfile
import unittest


MODULE = Path(__file__).resolve().parents[2] / 'src/runtime/service_profile.cmake'
PROJECT = r"""
cmake_minimum_required(VERSION 3.22)
project(service_profile LANGUAGES NONE)
set(CMAKE_CXX_COMPILER_ID "${compiler}")
if(NOT omit_cpu)
    add_library(ps5_cpu INTERFACE)
endif()
add_library(ps5_runtime INTERFACE)
set(files src/runtime/session.cpp src/runtime/dt_init.cpp src/runtime/bounded.cpp src/services/read.cpp)
target_sources(ps5_runtime PRIVATE ${files})
set_property(SOURCE ${files} PROPERTY COMPILE_OPTIONS original)
set_property(SOURCE ${files} PROPERTY OBJECT_DEPENDS previous)
include("${module}")
foreach(file IN LISTS files)
    get_source_file_property(opts "${file}" COMPILE_OPTIONS)
    get_source_file_property(deps "${file}" OBJECT_DEPENDS)
    file(APPEND "${CMAKE_BINARY_DIR}/properties" "${file}|${opts}|${deps}\n")
endforeach()
foreach(prop COMPILE_OPTIONS LINK_OPTIONS)
    get_property(global DIRECTORY PROPERTY ${prop})
    get_property(local TARGET ps5_runtime PROPERTY ${prop})
    get_property(exported TARGET ps5_runtime PROPERTY INTERFACE_${prop})
    if(global OR local OR exported OR CMAKE_CXX_FLAGS)
        message(FATAL_ERROR "flags escaped source scope")
    endif()
endforeach()
"""


class ServiceProfile(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        for f in ('runtime/session.cpp', 'runtime/dt_init.cpp', 'runtime/bounded.cpp', 'services/read.cpp'):
            path = self.root / 'src' / f
            path.parent.mkdir(exist_ok=True, parents=True)
            path.touch()
        (self.root / 'CMakeLists.txt').write_text(PROJECT)
        self.header = (self.root / 'native.hpp').as_posix()
        self.profile = (self.root / 'cpu profile.profdata').as_posix()
        Path(self.header).touch()
        Path(self.profile).touch()
        self.index = 0

    def configure(self, *, invalid=False, extra=(), dependency=(), **flags):
        self.index += 1
        out = self.root / str(self.index)
        options = dict(module=MODULE.as_posix(), compiler='AppleClang', PS5_FEXCORE='ON',
                       PS5_ARM_NATIVE_HEADER=self.header)
        options.update(flags)
        proc = subprocess.run(['cmake', '-S', self.root, '-B', out,
                               *(f'-D{k}={v}' for k, v in options.items())],
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        if invalid:
            self.assertNotEqual(proc.returncode, 0, proc.stdout)
            self.assertIn('PS5_ARM_SERVICE_PROFILE', proc.stdout)
            return
        self.assertEqual(proc.returncode, 0, proc.stdout)
        actual = (out / 'properties').read_text().splitlines()
        profiled = '|'.join([';'.join(('original', *extra)), ';'.join(('previous', *dependency))])
        self.assertEqual(actual, [f'src/runtime/session.cpp|{profiled}', f'src/runtime/dt_init.cpp|{profiled}',
                                  'src/runtime/bounded.cpp|original|previous', 'src/services/read.cpp|original|previous'])

    def test_opt_in(self):
        self.configure(omit_cpu='ON', PS5_FEXCORE='OFF', PS5_ARM_NATIVE_HEADER='')
        self.configure(PS5_CPU_PROFILE_GENERATE='ON')
        self.configure(PS5_ARM_SERVICE_PROFILE='OFF', PS5_CPU_PROFILE_USE=self.profile)

    def test_generate_and_use(self):
        self.configure(PS5_ARM_SERVICE_PROFILE='ON', PS5_CPU_PROFILE_GENERATE='ON',
                       extra=('-fprofile-instr-generate',))
        self.configure(PS5_ARM_SERVICE_PROFILE='ON', PS5_CPU_PROFILE_USE=self.profile, compiler='Clang',
                       extra=(f'-fprofile-instr-use={self.profile}', '-Werror=profile-instr-out-of-date',
                              '-Werror=profile-instr-unprofiled'), dependency=(self.profile,))

    def test_invalid(self):
        for bad in [dict(omit_cpu='ON'), dict(PS5_FEXCORE='OFF'), dict(PS5_CPU_AUTO_PGO='ON'),
                    dict(PS5_ARM_NATIVE_FIXTURE='ON'), dict(PS5_ARM_NATIVE_HEADER=''), dict(compiler='OtherClang'),
                    dict(PS5_CPU_PROFILE_GENERATE='OFF'), dict(PS5_CPU_PROFILE_USE=self.profile)]:
            with self.subTest(bad=bad):
                options = dict(PS5_ARM_SERVICE_PROFILE='ON', PS5_CPU_PROFILE_GENERATE='ON')
                options.update(bad)
                self.configure(invalid=True, **options)
        for path in ('missing', self.root.as_posix()):
            with self.subTest(path=path):
                self.configure(invalid=True, PS5_ARM_SERVICE_PROFILE='ON', PS5_CPU_PROFILE_USE=path)
                self.configure(invalid=True, PS5_ARM_SERVICE_PROFILE='ON', PS5_CPU_PROFILE_GENERATE='ON',
                               PS5_ARM_NATIVE_HEADER=path)


if __name__ == '__main__':
    unittest.main()
