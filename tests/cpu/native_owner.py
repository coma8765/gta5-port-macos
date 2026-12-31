"""Compare profile-fed and static ARM programs against independent retirement counters."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


BASE = 0x1900000
ROUNDS = 31
# Reusable S0 input. EAX=0xffffffff, EDX=1, ECX=31. The four instructions
# retire 124 times in total, then INT3 observes EAX=0x69 and ECX=0.
LOOP = bytes.fromhex('01d0 83f055 83e901 75f6 cc')
CHECKED_OFFSET = 160
CONTROLS = ('cd03', 'cd80', 'cc', 'f4', '0f01d0', '0f01fa', '0f01fb')


def static_seeds():
    # Independently seed each continuation, including after terminal traps.
    seeds = [16, 32, 64, 80, 99, 176, 208, 224, 235]
    for k, raw in enumerate(CONTROLS):
        pc = 112 + 8*k
        seeds.extend((pc, pc + len(raw)//2))
    return [(offset, 'symbol') for offset in seeds]


def write_image(include, image, *, loop_only):
    include.write_text(f'constexpr uint64_t code = {BASE}, rounds = {ROUNDS};\n'
                       f'constexpr bool loop_only = {str(loop_only).lower()};\n'
                       f'constexpr uint64_t checked_offset = {CHECKED_OFFSET};\n'
                       'constexpr uint8_t image[] = {' + ','.join(map(str, image)) + '};\n')


def static_image():
    # A separate static seed reaches INC R11, CPUID, INC R11, UD2.
    # The third increment must never be discovered or executed.
    image = LOOP.ljust(16, b'\xcc') + bytes.fromhex('49ffc3 0fa2 49ffc3 0f0b 49ffc3 cc')
    # Broadcast, shift, add and store both banks in a loop. A separate REP
    # entry exercises resumption with a partially consumed guest budget.
    image = image.ljust(32, b'\xcc') + bytes.fromhex(
        'c4e27d5907 c5fd72f01f c5fdfe07 c5fd7f06 83e901 75e9 cc')
    image = image.ljust(64, b'\xcc') + bytes.fromhex('f348a5 cc')
    # A padded CALL pushes the full eight-byte continuation. The callee
    # increments R11 and returns into a checked service boundary.
    image = image.ljust(80, b'\xcc') + bytes.fromhex('666648e8 08000000 cc')
    image = image.ljust(96, b'\xcc') + bytes.fromhex('49ffc3 c3')
    for k, raw in enumerate(CONTROLS):
        image = image.ljust(112 + 8*k, b'\xcc') + bytes.fromhex(raw + ' 49ffc3 cc')
    # Store a dword and reload the whole qword using a padded FS load.
    image = image.ljust(176, b'\xcc') + bytes.fromhex(
        '64c704252000000078563412 66666664488b042520000000 cc')
    # MOV [RSP-8],RDX; CALL [RSP-8]. Target either INC R11 or its RET at +99.
    image = image.ljust(208, b'\xcc') + bytes.fromhex('48895424f8 ff5424f8 cc')
    # Load YMM0 and MXCSR, set ADD flags, then trap. The continuation
    # saves both banks on the stack, reads FS:32 and falls back at LAHF.
    image = image.ljust(224, b'\xcc') + bytes.fromhex(
        'c5fe6f07 0fae5720 01d0 cc c5fe7f0424 0fae5c2420 644c8b1c2520000000 9f cc')
    return image


def generate_static(header, include, flags=()):
    from unittest.mock import patch
    sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
    import arm_native

    image = static_image()
    with tempfile.TemporaryDirectory() as folder:
        rx, generated = Path(folder) / 'rx', Path(folder) / 'static.hpp'
        rx.write_bytes(image)
        argv = [arm_native.__file__, '--static', str(rx), '--base', str(BASE),
                '--entry', str(BASE), *flags, '--output', str(generated)]
        with patch.object(sys, 'argv', argv):
            arm_native.main(seeds=static_seeds())
        header.write_bytes(generated.read_bytes())
    write_image(include, image, loop_only=True)


def generate_units(header, include, flags=()):
    # Exercise the launcher's shared resume path with the same cuts and
    # retirement checks as the offline static owner.
    sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
    import arm_prebuild
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        rx, empty = root / 'rx', root / 'empty'
        image = static_image()
        rx.write_bytes(image)
        empty.touch()
        parts = arm_prebuild.generate(rx, BASE, BASE, root / 'program.hpp', '--dispatch-stats' in flags,
                                     empty, empty, seeds=static_seeds(), timings={})
        # Combine the tiny units for one fixture translation unit.
        source = (root / 'shared.hpp').read_text()
        for part in parts:
            body = part.read_text().removeprefix('#define PS5_ARM_IMAGE_UNIT 1\n')
            # The combined fixture already has every declaration.
            include = part.with_suffix('.inc').name if part.stem.startswith('image') else 'shared.hpp'
            source += body.removeprefix(f'#include "{include}"\n')
        header.write_text(source)
    write_image(include, image, loop_only=True)


def generate(header, include, flags=()):
    tools = Path(__file__).resolve().parents[2] / 'tools'
    sys.path.insert(0, str(tools))
    from arm_native import decoder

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
    program(0, LOOP.hex())
    program(32, LOOP.hex(), 2, 5)
    # Keep dirty YMM0 across the gap. LAHF sees the carry from ADD
    # on the reference path. A separate read tests a real data fault.
    program(64, 'c5fe6f07 01d0 83f055 83e901 c5fe7f06 cc', 6, 9)
    program(96, '01d0 9f 83e901 cc', 2, 3)
    program(128, '01d0 418b00 83e901 cc', 2, 5)
    # Same work inside the admitted image, deliberately absent from the profile.
    image.extend(b'\xcc' * (CHECKED_OFFSET - len(image)))
    image.extend(LOOP + b"\xc3")
    # A former launcher published a service tail outside the image.
    # Its absence in this session must not veto the generated loops.
    span(32768, bytes.fromhex('4489d8c3'))
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        for index, row in enumerate(rows):
            row.update(id=index, insns=len(list(decoder.disasm_lite(bytes.fromhex(row['hex']), row['pc']))))
        (root/'blocks.jsonl').write_text(''.join(json.dumps(r)+'\n' for r in rows))
        (root/'sites').write_text(''.join('{id}\t{pc}\t{insns}\t{hex}\n'.format(**r) for r in rows))
        (root/'rx').write_bytes(image.ljust(4097, b'\0'))
        (root/'trace').write_bytes(BASE.to_bytes(8, 'little'))
        subprocess.run([sys.executable, '-B', tools/'arm_native.py',
                        '--profile', root, '--warm-sites', root/'sites', '--include-startup',
                        '--startup-text', str(BASE), root/'rx', '--graph-trace', root/'trace',
                        *flags, '--output', root/'combined.hpp'], check=True)
        header.write_bytes((root/'combined.hpp').read_bytes())
    write_image(include, image, loop_only=False)


def check_transitions(log, fex, require):
    sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
    from arm_transitions import transitions

    # Reconcile every attempt and reference call with the independent FEX
    # counters, including elapsed time, then check the known guest paths.
    frames = transitions(log, len(fex))
    for n, frame in enumerate(frames):
        if n == 10:
            attempts = sum(frame['service', phase][0] for phase in
                           ('checked', 'empty', 'retry_checked', 'retry_empty'))
            require(attempts == fex[n][3] > 0 and frame['service', 'reference'][0] == fex[n][19],
                    'service RET attribution')
            continue
        require(not any(count for (site, _), (count, _) in frame.items() if site == 'service'),
                'ordinary fixture classified as service return')
        counts = {phase: count for (site, phase), (count, _) in frame.items() if site == 'other'}
        if n in (1, 8):
            require(counts['checked'] == counts['reentry'] == ROUNDS and
                    counts['flags'] == 2*ROUNDS, 'mixed loop handoff')
        if n in (4, 5):
            require(counts['empty'] + counts['retry_empty'] == fex[n][3],
                    'failed gap retired checked work')
        if n == 9:
            require(counts['checked'] + counts['retry_checked'] == 4*ROUNDS and
                    not counts['reentry'], 'checked-only loop')


def run(exe, benchmark=False, reject=None, static=False, transitions=False, cuts=False, guarded=False, lazy=True):
    env = {k: v for k, v in os.environ.items() if not k.startswith('PS5_')}
    env.update(PS5_FEX_PRIMARY='1', PS5_FEX_CONTINUOUS='1', PS5_FEX_MULTIBLOCK='1',
               PS5_FEX_PREFIX_POLLS='1', PS5_FEX_LAZY_STATE=str(int(lazy)),
               PS5_FEX_TIMING=str(int(not benchmark)))
    if transitions:
        env['PS5_FEX_TRANSITIONS'] = '1'
    cmd = [exe, '--benchmark'] if benchmark else [exe]
    if reject:
        cmd.append(reject)
    if cuts:
        cmd.append('--cuts')
    if guarded:
        cmd.append('--guarded')
    proc = subprocess.run(cmd, env=env, stderr=subprocess.PIPE, text=True)
    if proc.returncode:
        sys.stderr.write(proc.stderr)
        proc.check_returncode()
    if not transitions and 'ARM_TRANSITION ' in proc.stderr:
        raise RuntimeError('transition profiling enabled by default')
    warm, = [line for line in proc.stderr.splitlines() if line.startswith('ARM_WARM ')]
    preparation = dict(item.split('=') for item in warm.split()[1:])
    if int(preparation['wall_ns']) <= 0:
        raise RuntimeError('missing ARM preparation time')
    if static and (int(preparation['regions']) or 'ARM_OFFLINE ' in proc.stderr):
        raise RuntimeError('unexpected warm hints in static fixture')
    if benchmark:
        return

    def rows(tag):
        return [list(map(int, line.split()[1:])) for line in proc.stderr.splitlines()
                if line.startswith(tag + ' ')]

    def require(ok, why):
        if not ok:
            raise RuntimeError(f'{why}\n{proc.stderr}')

    reports = [dict(item.split('=') for item in line.split()[1:])
               for line in proc.stderr.splitlines() if line.startswith('FEX_LAZY_STATE ')]
    if reject:
        if reject in ('--wrong-image', '--split'):
            require(not reports, 'lazy transfers enabled before admission')
        stats, = [json.loads(line.removeprefix('FEX_STATS ')) for line in proc.stderr.splitlines()
                  if line.startswith('FEX_STATS ')]
        require(stats['dispatches'] == stats['native_instructions'] == stats['fallback_calls'] == 0,
                f'{reject} dispatched without ARM admission')
        return

    def deltas(tag, count=11):
        frames = rows(tag)
        require([r[0] for r in frames] == list(range(1, count+1)), tag)
        return [[x-y for x, y in zip(a, b)] for a, b in zip(frames, [[0]*len(frames[0])] + frames)]

    if cuts:
        if lazy and 'RESIDENT_AVAILABLE' in proc.stderr:
            require(len(reports) == 1 and int(reports[0]['resumes']) > 0 and int(reports[0]['spills']) > 0,
                    'missing unguarded register reuse or spill')
        else:
            require(not reports, 'unexpected lazy register transfers')
        # (whole graph iterations, partial instructions, terminal INT3)
        steps = [(0, 1, 0), (0, 1, 0), (ROUNDS-1, 2, 1)]
        for cut in (2, 3, 4*ROUNDS-1):
            whole, part = divmod(cut, 4)
            steps.extend(((whole, part, 0), (ROUNDS-whole-1, 4-part, 1)))
        arm, fex, owner, regions = (deltas(tag, len(steps)) for tag in
                                    ('ARM_NATIVE', 'FEX_FRAME', 'ARM_OWNER', 'ARM_REGIONS'))
        for i, (loops, instructions, trap) in enumerate(steps):
            work = 4*loops + instructions
            # Trained code keeps its original checked path at these cuts.
            checked = 0 if static else instructions
            require(arm[i][3] == work-checked and arm[i][6:8] == [0, checked] and
                    owner[i][1:] == [1, 0, checked], 'wrong budget dispatch')
            require(fex[i][1:4] == [work+trap, work, checked] and not fex[i][19],
                    'lost work or unexpected fallback at cut')
            require(regions[i][3] == (4*loops if static else 0), 'wrong graph charges at cut')
        return

    if static:
        arm, *controls = deltas('ARM_NATIVE', 1 + 2*len(CONTROLS))
        require(all(frame[3] == 0 for frame in controls[::2]), 'checked controls retired natively')
        fex = rows('FEX_FRAME')[0]
        regions = rows('ARM_REGIONS')[0]
        require(rows('ARM_OWNER')[0] == [1, 1, 0, 0], 'static loop left its owner')
        require(arm[0] == fex[0] == 1 and arm[2:4] == [1, 4*ROUNDS] and
                arm[4] > 0 and arm[5] > 0 and arm[6:8] == [0, 0],
                'missing static program retirement')
        require(fex[1:4] == [4*ROUNDS+1, 4*ROUNDS, 0] and not fex[19],
                'static loop used checked execution or lost charges')
        # A generated ordinary block could also retire the entire loop.
        # Only executed graph nodes count toward region coverage here.
        require(regions[0] == 1 and 0 < regions[1] <= regions[2] <= arm[4] and
                0 < regions[3] <= arm[3], 'no executed static graph')
        return

    arm, fex = deltas('ARM_NATIVE'), deltas('FEX_FRAME')
    owner = deltas('ARM_OWNER')
    summary, = [dict(item.split('=') for item in line.split()[1:])
                for line in proc.stderr.splitlines() if line.startswith('ARM_CHECKED_SUMMARY ')]
    counts = {key: int(value) for key, value in summary.items()}
    require(counts['requests'] == sum(frame[3] for frame in owner) ==
            counts['missing'] + counts['zero'], 'incomplete owner fallback accounting')
    require(2*ROUNDS <= counts['reentries'] <= counts['steps'] < counts['requests'],
            'lost productive re-entry or failed recovery')
    require(owner[0][1:] == [1, 0, 0], 'checked adapter in native-only loop')
    # FEX_FRAME.native pools both engines. The owner can run without a
    # single generated instruction, even with a matching image.
    require(owner[9][1:] == [1, 0, 4*ROUNDS] and arm[9][2:5] == [0, 0, 0]
            and arm[9][7] == 4*ROUNDS and fex[9][1:3] == fex[0][1:3]
            and fex[9][3] >= 4*ROUNDS and not fex[9][19], 'checked-only retirement')
    require(owner[1][1:] == [1, 0, ROUNDS], 'mixed ownership')
    require(owner[6][1] == 0 and owner[6][2] > 0 and owner[7][1:3] == [2, 1],
            'stale generation failed to recover after bounded refresh')
    require(owner[8][1:] == [1, 0, ROUNDS] and arm[8][3] == 3*ROUNDS and arm[8][7] == ROUNDS,
            'finite quantum did not return to native after each checked instruction')
    for tag in ('ARM_DEADLINE', 'ARM_DUE'):
        # Both finite runs poll on quantum entry. Only the two-charge
        # refresh reaches its last-instruction adapter poll.
        expected = [0]*7 + [1, int(tag == 'ARM_DEADLINE'), 0, 0]
        require([r[:2] for r in rows(tag)] == [[n, v] for n, v in enumerate(expected, 1)], tag)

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
    if transitions:
        check_transitions(proc.stderr, fex, require)
    return owner, [r[:8] for r in arm], [(r[1:4], r[5], r[19]) for r in fex], sites


if __name__ == '__main__':
    generators = {'--generate': generate, '--generate-static': generate_static, '--generate-units': generate_units}
    if sys.argv[1] in generators:
        if sys.argv[4:] not in ([], ['--dispatch-stats']):
            raise SystemExit('unexpected fixture generator flags')
        generators[sys.argv[1]](Path(sys.argv[2]), Path(sys.argv[3]), sys.argv[4:])
    elif sys.argv[2:] == ['--benchmark']:
        run(sys.argv[1], benchmark=True)
    else:
        static = sys.argv[2:] == ['--static']
        control = run(sys.argv[1], static=static)
        run(sys.argv[1], static=static, guarded=True)
        run(sys.argv[1], static=static, cuts=True)
        if static:
            run(sys.argv[1], static=True, cuts=True, lazy=False)
        if not static:
            if run(sys.argv[1], transitions=True) != control:
                raise RuntimeError('transition profiling changed guest work or dispatch')
            run(sys.argv[1], reject='--split')
        for case in ('--wrong-image', '--patch-before-start', '--reprepare'):
            run(sys.argv[1], reject=case, static=static)
