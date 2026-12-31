"""The owner benchmark accepts only the stock macOS static Release recipe."""
import hashlib
import json
from pathlib import Path
import re
import shlex
import subprocess

import arm_spans
from arm_prebuild import ROOT, recipe

SOURCE = ROOT / 'src/cpu/arm_native.cpp'
LINK = Path('CMakeFiles/ps5_live.dir/link.txt')
OBJECTS = ['CMakeFiles/ps5_live.dir/experiments/live/' + name + '.o'
           for name in ('main.cpp', 'progression.mm', 'realtime_launch.cpp', 'window.mm')]
OBJECTS += ['CMakeFiles/live_build_id.dir/live_build.cpp.o']
ARCHIVES = ['lib' + name + '.a' for name in (
    'live_session', 'live_indexed_metal', 'live_indexed_compiler', 'feedback_metal',
    'ps5_runtime', 'ps5_content', 'ps5_loader', 'ps5_cpu', 'ps5_audio', 'ps5_gpu', 'ps5_gpu_metal')]
ARCHIVES += ['experiments/gpu/libgpu_' + name + '.a' for name in (
    'realtime_shaders', 'compiled_artifact', 'realtime_shader_key')]
FRAMEWORKS = {'AppKit', 'QuartzCore', 'Foundation', 'Metal', 'AudioUnit', 'AudioToolbox'}


def require(ok):
    if not ok:
        raise ValueError('unexpected static Release command')


def tool(*args):
    return subprocess.check_output(['/usr/bin/xcrun', *args], text=True,
                                   env={'PATH': '/usr/bin:/bin'}).strip()


def expand(argv, build, files):
    # Materialize once. The private compiler never reopens a response file,
    # consults a default config file or interprets a different quoting dialect.
    for arg in argv:
        if not arg.startswith('@'):
            yield arg
            continue
        path = build / arg[1:]
        require(path.suffix == '.rsp' and path.resolve(strict=True) == path
                and path.is_relative_to(build) and path not in files
                and path.stat().st_size <= 1 << 20)
        files[path] = path.relative_to(build)
        yield from expand(shlex.split(path.read_text()), build, files)


def platform_args(args, sdk):
    if '-arch' in args:
        i = args.index('-arch')
        require(args[i + 1] == 'arm64')
        del args[i:i+2]
    if '-isysroot' in args:
        i = args.index('-isysroot')
        require(Path(args[i + 1]).resolve() == sdk)
        del args[i:i+2]
    return [a for a in args if not re.fullmatch(r'-mmacosx-version-min=[0-9]+(\.[0-9]+)*', a)]


def release(build, dest):
    """Check a closed list of flags and paths, then relocate only those inputs."""
    cache = dict(re.findall(r'^(\w+):\w+=(.*)$', (build / 'CMakeCache.txt').read_text(), re.M))
    require(cache['CMAKE_BUILD_TYPE'] == 'Release' and cache['CMAKE_GENERATOR'] == 'Unix Makefiles'
            and cache['PS5_ARM_STATIC_LAUNCH'] == 'ON' and cache['PS5_CPU_AUTO_PGO'] == 'OFF'
            and not any(v for k, v in cache.items() if k.endswith('_LAUNCHER')))
    files = {build / p: Path(p) for p in ('CMakeCache.txt', 'compile_commands.json', LINK,
                                         'ps5_live', 'ps5_native_text', 'ps5run', *OBJECTS, *ARCHIVES)}
    cc, link, macro = recipe(build)
    require(cc[0] == link[0] == cache['CMAKE_CXX_COMPILER']
            and cc[0] in ('/usr/bin/c++', '/usr/bin/clang++', tool('--find', 'clang++')))
    sdk = Path(tool('--sdk', 'macosx', '--show-sdk-path')).resolve()
    cc = list(expand(cc, build, files))
    link = list(expand(link, build, files))

    # Exact argv also rejects overrides hidden behind -Xclang, -mllvm,
    # -Xarch_*, -Wl, additional -O switches, precompiled headers and caches.
    flags = platform_args(cc[1:], sdk)
    unicorn = Path(cache['CPU_LIBRARY']).parent.parent
    fex = Path(flags[flags.index('-isystem') + 1]).parent
    require(unicorn.is_absolute() and fex.is_absolute() and unicorn != fex and
            cache['CPU_LIBRARY'] == str(unicorn / 'lib/libunicorn.a') and
            (fex == Path(cache['FEX_ROOT']) if cache['FEX_ROOT'] else
             re.fullmatch('deps/fex-[a-f0-9]{64}/[A-Za-z0-9]+', str(fex.relative_to(build)))))
    require(flags == [
        '-DPS5_ARM_FIXED_PAGES', macro, '-DPS5_ARM_SERVICE_RESUME', '-DPS5_FEXCORE',
        '-DPS5_FEX_CHECKED_IR', '-DPS5_TRACE_SCOPED_MAP=0', '-I' + str(ROOT / 'include'),
        '-I' + str(unicorn / 'include'), '-isystem', str(fex / 'include'),
        '-isystem', str(fex / 'generated'), '-O3', '-DNDEBUG', '-std=c++20',
        '-o', 'CMakeFiles/ps5_cpu.dir/src/cpu/arm_native.cpp.o', '-c', str(SOURCE)])

    libraries = platform_args(link[1:], sdk)
    require(libraries[:2] == ['-O3', '-DNDEBUG'])
    libraries = libraries[2:]
    for arg in ('-Wl,-search_paths_first', '-Wl,-headerpad_max_install_names'):
        if libraries and libraries[0] == arg:
            libraries.pop(0)
    require(libraries[:len(OBJECTS)+2] == [*OBJECTS, '-o', 'ps5_live'])
    libraries = libraries[len(OBJECTS)+2:]
    while '-framework' in libraries:
        i = libraries.index('-framework')
        require(libraries[i + 1] in FRAMEWORKS)
        del libraries[i:i+2]
    zlib = Path(cache['ZLIB_LIBRARY_RELEASE'])
    require(zlib.resolve() == (sdk / 'usr/lib/libz.tbd').resolve())
    # FEX's install script symlinks each public tree into its checkout.
    for name, root, archive, includes in [
            ('unicorn', unicorn, 'libunicorn.a', ['include/unicorn']),
            ('fex', fex, 'libFEXCore.a', ['include/FEXCore', 'include/fmt',
                                         'include/ankerl', 'generated/FEXCore'])]:
        prefix = Path('deps') / name
        for subtree in includes:
            source = (root / subtree).resolve(strict=True)
            require(source.is_relative_to(root.resolve()))
            for path in source.rglob('*'):
                if path.suffix in ('.h', '.hpp', '.inl', '.inc') and path.is_file():
                    files[path] = prefix / subtree / path.relative_to(source)
        for folder in {Path(subtree).parts[0] for subtree in includes}:
            flag = '-I' if root == unicorn else ''
            cc[cc.index(flag + str(root / folder))] = flag + str(dest / prefix / folder)
        path = root / 'lib' / archive
        files[path] = prefix / 'lib' / archive
        arg, = [arg for arg in libraries if build / arg == path]
        link[link.index(arg)] = str(files[path])
        libraries.remove(arg)
    require(set(libraries) == {*ARCHIVES, str(zlib)})
    for argv in (cc, link):
        argv.insert(1, '--no-default-config')
    return files, cc, link


def members(path):
    """Hash every member of a Darwin archive, preserving order and duplicate names."""
    result = []
    with path.open('rb') as stream:
        require(stream.read(8) == b'!<arch>\n')
        while header := stream.read(60):
            require(len(header) == 60 and header[-2:] == b'`\n')
            name = header[:16].rstrip()
            size = int(header[48:58])
            require(0 < size <= path.stat().st_size)
            payload = stream.read(size)
            require(len(payload) == size)
            if name.startswith(b'#1/'):
                length = int(name[3:])
                require(0 < length < size)
                name, payload = payload[:length].rstrip(b'\0'), payload[length:]
            if not name.startswith(b'__.SYMDEF'):
                require(name.endswith(b'.o'))
                result.append(dict(name=name.decode(), sha256=hashlib.sha256(payload).hexdigest()))
            if size % 2:
                stream.read(1)
    require(result)
    return result


def generic_inputs(build):
    files, _, _ = release(build, build)
    for path in files:
        require(path.is_file() and not path.is_symlink())
        if path.suffix == '.a':
            # A thin archive would silently read additional external objects.
            with path.open('rb') as archive:
                require(archive.read(8) == b'!<arch>\n')
    return files


def relocate(original, build):
    _, cc, link = release(original, build)
    owner = dict(directory=str(build), file=str(SOURCE), command=shlex.join(cc))
    (build / 'compile_commands.json').write_text(json.dumps([owner]))
    (build / LINK).write_text(shlex.join(link))
    return recipe(build)


def check_compile(approved, command, header, *, span_count=0):
    cc, _, macro = approved
    expected = cc.copy()
    if header.name in ('span_data.s', 'resume_data.s'):
        expected[cc.index(macro)] = '-Qunused-arguments'
        expected[cc.index(str(SOURCE))] = header.name
    else:
        expected[cc.index(macro)] = f'-DPS5_ARM_NATIVE_HEADER="{header}"'
    expected[cc.index('-o') + 1] = str(header.with_suffix('.o'))
    if header.name == 'program.hpp':
        expected.extend(arm_spans.owner_flags(span_count))
    require(list(map(str, command)) == expected)
    return expected


def check_link(approved, command, objects, worker):
    _, link, _ = approved
    i = link.index('-o')
    # Derive the one permitted segment option from the audited inventory.
    flags = ['-Wl,-segprot,__PS5_RESUME,r,r'] if any(p.name == 'resume_data.o' for p in objects) else []
    expected = [*link[:i], *map(str, objects), *flags, '-o', str(worker), *link[i+2:]]
    require(objects and len(objects) == len(set(objects)) and list(map(str, command)) == expected)
    return expected
