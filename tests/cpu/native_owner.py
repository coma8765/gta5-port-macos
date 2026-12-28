"""Generate paired loops, then independently check real execution counters."""
import os
from pathlib import Path
import subprocess
import sys


BASE = 0x1900000
ROUNDS = 31


def generate(header, include):
    sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
    from arm_native import emit, inventory

    rows, image = [], bytearray()

    def span(offset, data):
        rows.append(dict(pc=BASE+offset, hex=data.hex(), retired=1))

    def program(offset, raw, start=None, end=None):
        code = bytes.fromhex(raw)
        image.extend(b'\xcc' * (offset - len(image)))
        image.extend(code)
        span(offset, code[:start])
        if end is not None:
            span(offset+end, code[end:])

    # Identical ADD EAX,EDX / XOR EAX,85 / SUB ECX,1 / JNZ loops.
    # Only the second profile omits the XOR. Both use the live INT3.
    loop = '01d0 83f055 83e901 75f6 cc'
    program(0, loop)
    program(32, loop, 2, 5)
    # Keep dirty YMM0 across the gap. LAHF sees the carry from ADD
    # on the reference path. A separate read tests a real data fault.
    program(64, 'c5fe6f07 01d0 83f055 83e901 c5fe7f06 cc', 6, 9)
    program(96, '01d0 9f 83e901 cc', 2, 3)
    program(128, '01d0 418b00 83e901 cc', 2, 5)
    blocks, spans, observed = inventory(rows, len(rows))
    header.write_text('\n'.join(emit(blocks, spans, observed)) + '\n')
    include.write_text(f'constexpr uint64_t code = {BASE}, rounds = {ROUNDS};\n'
                       'constexpr uint8_t image[] = {' + ','.join(map(str, image)) + '};\n')


def run(exe, enabled, benchmark=False):
    env = {k: v for k, v in os.environ.items() if not k.startswith('PS5_')}
    env.update(PS5_FEX_PRIMARY='1', PS5_FEX_CONTINUOUS='1', PS5_FEX_MULTIBLOCK='1',
               PS5_FEX_PREFIX_POLLS='1', PS5_FEX_LAZY_STATE='1', PS5_EXPERIMENT_ARM_NATIVE='1',
               PS5_FEX_TIMING=str(int(not benchmark)), PS5_EXPERIMENT_ARM_RUNTIME=str(enabled))
    cmd = [exe, '--benchmark'] if benchmark else [exe]
    proc = subprocess.run(cmd, env=env, stderr=subprocess.PIPE, text=True)
    if proc.returncode:
        sys.stderr.write(proc.stderr)
        proc.check_returncode()
    if benchmark:
        return

    def rows(tag):
        return [list(map(int, line.split()[1:])) for line in proc.stderr.splitlines()
                if line.startswith(tag + ' ')]

    def require(ok, why):
        if not ok:
            raise RuntimeError(f'{why}\n{proc.stderr}')

    def deltas(tag):
        frames = rows(tag)
        require([r[0] for r in frames] == list(range(1, 9)), tag)
        return [[x-y for x, y in zip(a, b)] for a, b in zip(frames, [[0]*len(frames[0])] + frames)]

    arm, fex = deltas('ARM_NATIVE'), deltas('FEX_FRAME')
    if enabled:
        owner = deltas('ARM_OWNER')
        require(owner[0][1:] == [1, 0, 0], 'checked adapter in native-only loop')
        require(owner[1][1:] == [1, 0, ROUNDS], 'mixed ownership')
        require(owner[6][1] == 0 and owner[6][2] > 0 and owner[7][1:3] == [1, 1],
                'stale generation failed to recover after bounded refresh')
        for tag in ('ARM_DEADLINE', 'ARM_DUE'):
            require([r[:2] for r in rows(tag)[:-1]] == [[n, 0] for n in range(1, 8)], tag)
    else:
        require(not rows('ARM_OWNER'), 'unexpected opt-in diagnostics')

    # A gap splits productive entries, never internal edges. The last
    # SUB/JNZ must return to generated code before the service.
    for n, entries, generated, checked in ((0, 1, 4*ROUNDS, 0),
                                           (1, ROUNDS+1, 3*ROUNDS, ROUNDS),
                                           (2, 1, 2, 0), (3, 2, 4, 1)):
        require(arm[n][2:4] == [entries, generated] and arm[n][7] == checked,
                'incorrect execution split')
        require(fex[n][1:4] == [generated+checked+(n != 2), generated+checked, checked] and
                fex[n][19] == 0, 'incorrect guest charges')
    sites = rows('ARM_CALLSITE')
    require([r for r in sites if r[0] == 2] == [[2, BASE+34, ROUNDS, 0, ROUNDS, 0]],
            'missing checked XOR')
    for n, gap in ((4, 98), (5, 130)):
        attempts = fex[n][3]
        require(attempts > 0 and not arm[n][7] and fex[n][19] == 1 and
                [r for r in sites if r[0] == n+1] == [[n+1, BASE+gap, attempts, attempts, 0, 0]],
                'lost zero-progress call or reference recovery')
    require(arm[4][3] == 2 and arm[5][3] == 1 and arm[6][3] == 0, 'recovery or stale generation')


if __name__ == '__main__':
    if sys.argv[1] == '--generate':
        generate(Path(sys.argv[2]), Path(sys.argv[3]))
    elif sys.argv[2:] == ['--benchmark']:
        for enabled in (0, 1, 1, 0):
            run(sys.argv[1], enabled, benchmark=True)
    else:
        run(sys.argv[1], 0)
        run(sys.argv[1], 1)
