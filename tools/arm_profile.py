"""Collect an unscored CPU training window from a trusted local ps5_live build."""
import argparse
import json
import os
from pathlib import Path
import re
import stat
import subprocess
import sys
import tempfile

import fex_bench


class ProfileError(ValueError):
    pass


def require(ok, message):
    if not ok:
        raise ProfileError(message)


KEYS = fex_bench.FRAME_KEYS + ('queue', 'terminal_draws', 'inline_draws', 'zero_draws',
                              'flip_offset', 'frame_lag', 'cross_frame')


def verify(log, reference, after, end):
    # Presentation may lag CPU execution. Anchor markers to CPU reports.
    records = []
    markers = []
    native = fex = 0
    with log.open() as stream:
        for raw in stream:
            line = raw.removesuffix('\n')
            if line.lstrip().startswith('ARM_PROFILE_'):
                markers.append((native, fex, line))
            elif line.startswith(('ARM_NATIVE ', 'ARM_NATIVE_THREADS ', 'FEX_FRAME ')):
                records.append(line)
                native += line.startswith('ARM_NATIVE ')
                fex += line.startswith('FEX_FRAME ')
    require(markers == [(after, after, f'ARM_PROFILE_RESET {after}'),
                        (end, end, f'ARM_PROFILE_DUMP {end} 0')], 'invalid training markers')
    arm = fex_bench.arm_report(records, after, end, '1')
    require(not arm['rejected'], 'ARM program rejected during training')
    actual, expected = fex_bench.frames(log), fex_bench.frames(reference)
    require(len(actual) == end <= len(expected), 'incomplete frame prefix')
    for seq, (a, b) in enumerate(zip(actual, expected), 1):
        for row in (a, b):
            require(isinstance(row, dict) and row.get('sequence') == seq and all(
                type(row.get(k)) is (bool if k == 'cross_frame' else int) and row[k] >= 0
                for k in KEYS), f'invalid frame {seq}')
        require(all(a[k] == b[k] for k in KEYS), f'frame {seq} changed')
    return arm


def collect(window, reference, output, command):
    require(re.fullmatch(r'[1-9][0-9]{0,9}:[1-9][0-9]{0,9}', window), 'expected AFTER:END')
    after, end = map(int, window.split(':'))
    require(after < end <= 0xffffffff, 'invalid profile bounds')
    require(os.environ.get('PS5_EXPERIMENT_ARM_NATIVE') == '1', 'enable the ARM experiment')
    require(command and Path(command[0]).name == 'ps5_live', 'expected ps5_live after --')
    program = Path(command[0]).resolve(strict=True)
    require(program.name == 'ps5_live' and program.is_file() and os.access(program, os.X_OK),
            'expected an executable ps5_live')
    cache = (program.parent / 'CMakeCache.txt').read_text()
    settings = dict(re.findall(r'^(PS5_\w+):\w+=(.*)$', cache, re.M))
    require(settings.get('PS5_ARM_PROFILE_WINDOW') == window and
            settings.get('PS5_FEXCORE') == settings.get('PS5_CPU_PROFILE_GENERATE') == 'ON' and
            settings.get('PS5_CPU_AUTO_PGO') == 'OFF' and settings.get('PS5_ARM_NATIVE_HEADER'),
            'expected a matching training build')
    flags = ('--execute-launch', '--experimental-fexcore', '--experimental-realtime', '--realtime-frames')
    require(all(command.count(x) == 1 for x in flags), 'expected a realtime FEX launch')
    index = command.index('--realtime-frames') + 1
    require(index < len(command) and command[index] == str(end), 'realtime frames must equal END')
    require(reference.is_file(), 'missing reference log')
    output = output.absolute()
    require('%' not in str(output), 'profile directory cannot contain LLVM substitutions')
    output.mkdir(mode=0o700)
    env = dict(os.environ, LLVM_PROFILE_FILE=str(output / 'train-%p.profraw'))
    with (output / 'stdout.log').open('x') as out, (output / 'stderr.log').open('x') as err:
        child = subprocess.Popen([str(program), *command[1:]], env=env, stdout=out, stderr=err)
        status = child.wait()
    require(status == 0 and type(child.pid) is int and child.pid > 0, 'ps5_live failed')
    with (output / 'pid').open('x') as pid:
        print(child.pid, file=pid)
    arm = verify(output / 'stderr.log', reference, after, end)
    # Instrumented helper processes inherit LLVM_PROFILE_FILE. Never merge them.
    raw = output / f'train-{child.pid}.profraw'
    info = raw.lstat()
    require(stat.S_ISREG(info.st_mode) and info.st_nlink == 1 and info.st_size > 0,
            'invalid parent profile')
    with tempfile.TemporaryDirectory(dir=output) as tmp:
        merged = Path(tmp) / 'cpu.profdata'
        with (output / 'merge.log').open('x') as log:
            for args in (['merge', '-j', '2', '-o', str(merged), str(raw)], ['show', str(merged)]):
                subprocess.run(['xcrun', 'llvm-profdata', *args], check=True,
                               stdout=log, stderr=subprocess.STDOUT)
        require(merged.is_file() and merged.stat().st_size > 0, 'empty merged profile')
        os.link(merged, output / 'cpu.profdata')
    print(json.dumps(dict(window=window, verified_frames=end, frame_keys=len(KEYS),
                          arm_entries=arm['entries'], arm_charges=arm['charges'],
                          parent_profiles=1, raw_bytes=info.st_size)))


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--window', required=True, metavar='AFTER:END')
    parser.add_argument('--reference', required=True, type=Path, metavar='STDERR_LOG')
    parser.add_argument('--output', required=True, type=Path, metavar='NEW_DIRECTORY')
    parser.add_argument('command', nargs=argparse.REMAINDER, help='-- PATH/ps5_live [live arguments]')
    args = parser.parse_args(argv)
    try:
        require(args.command[:1] == ['--'], 'supply the live command after --')
        collect(args.window, args.reference, args.output, args.command[1:])
    except (OSError, ValueError, subprocess.CalledProcessError) as exc:
        reason = str(exc) if isinstance(exc, ProfileError) else type(exc).__name__
        print(f'Profile collection failed ({reason}). Check settings and private logs.',
              file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
