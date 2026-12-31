"""Generated pixel predicates only. Run with python3 -B tools/test_shader_1662.py --probe FILE.

For extra source checks, use --prepare DIR to write a private copy of the
analyzer's probe.cpp into an empty build directory. Build the analyzer with
that translation unit in place of the regular probe.cpp and add --source
to the test command. No Metal compiler or device is used.
"""
import argparse
from pathlib import Path
import struct
import subprocess
import tempfile

TOOLS = Path(__file__).parent
END = (0xF800180F, 0, 0xBF810000)  # uncompressed v0 for all four channels
MOV0 = 0x7E000280
MOV1 = 0x7E000281
VCC = 106


def mov(reg, value):
    return 0x7E0002FF | reg << 17, value


def compare(op, src0=257, src1=2):
    return 0x7C000000 | op << 17 | src1 << 9 | src0


def sdwa(op, src0, src1, flags, dst=None):
    return compare(op, 249, src1), flags | src0 | (0 if dst is None else 0x8000 | dst << 8)


def scalar(op, a, b):
    return 0xBF000000 | op << 16 | b << 8 | a


def sop2(op, dst, a, b):
    return 0x80000000 | op << 23 | dst << 16 | b << 8 | a


def save(dst, source):
    return 0xBE802400 | dst << 16 | source


def restore(source):
    return 0xBEFE0400 | source


def select(pair):
    return 0xD5010000, pair << 18 | 129 << 9 | 128


# Operand bit patterns and the expected selected bit, independently of the
# implementation's ordering key. Include both positions of a NaN operand.
FLOATS = (
    (2, 0x80000000, 0, True),
    (13, 0, 0x80000000, False),
    (3, 0x3F800000, 0x3F800000, True),
    (1, 0xC0000000, 0xBF800000, True),
    (4, 0x7F800000, 0x3F800000, True),
    (6, 0xBF800000, 0, False),
    (13, 0xFFC00001, 0, True),
    (14, 0, 0x7FC00000, True),
    (11, 0x7FC00000, 0, True),
    (5, 0, 0x7FC00000, False),
    (2, 0x7FC00000, 0x7FC00000, False),
)


def prepare(out):
    # Static assertions check the actual integer-only MSL helper as constexpr
    # C++ in this analyzer build. Only synthetic fixtures request source text.
    helper = (TOOLS / 'anyps5/archive_pixel_predicates.hpp').read_text()
    helper = helper.split('float_msl = R"(')[1].split(')";')[0].replace('inline ', 'constexpr ')
    checks = ['namespace fixture { using uint = uint32_t;', helper]
    for op, a, b, expected in FLOATS:
        checks.append(f'static_assert(pixel_compare({a}u,{b}u,{op}u) == {int(expected)});')
    checks.append('}')
    probe = (TOOLS / 'shader_analysis/probe.cpp').read_text()
    marker = 'line("direct_msl","ok",std::to_string(mode));'
    assert probe.count(marker) == 1
    probe = probe.replace(marker, '''if (file.starts_with("pixel-generated-"))
                std::cerr << "@@" << file << "\\n" << stage.source;
            ''' + marker)
    with (out / 'probe.cpp').open('x') as f:
        f.write(probe + '\n' + '\n'.join(checks) + '\n')


def fixtures():
    # Each positive specifies the relevant pieces of the emitted expression.
    for index, (op, a, b, _) in enumerate(FLOATS):
        yield (f'float{index}', (*mov(1, a), *mov(2, b), compare(op), *select(VCC)),
               [f'bool p16 = pixel_compare(r0, r8, {op}u);', '(p16) ? 1u : 0u'])
    for name, op, expr in [('negative', 0x81, 'as_type<int>(r0) < as_type<int>(r8)'),
                           ('high', 0xC6, 'r0 >= r8'), ('unsigned', 0xC1, 'r0 < r8'),
                           ('unequal', 0xC5, 'r0 != r8'), ('equal', 0x82, 'r0 == r8')]:
        yield name, (*mov(1, 0x80000000), *mov(2, 1), compare(op), *select(VCC)), [
            'uint r0 = 2147483648u;', 'uint r8 = 1u;', f'bool p16 = {expr};', '(p16) ? 1u : 0u']

    vcc = sdwa(13, 128, 0, 0x86860000)
    pair = sdwa(3, 128, 1, 0x06860000, 6)
    nlt = sdwa(14, 1, 0, 0x86060000)
    init = (MOV0, *mov(1, 0xBF800000))
    guarded = (*init, *nlt, save(VCC, VCC), 0xBF880001, MOV1, restore(VCC))
    yield 'uniform', (MOV0, *vcc, 0xBF860001, MOV1), [
        'pixel_compare(0u, user_data[0], 13u)', 'join20_0 = p4 ? r16 : r0;', 'uint4(join20_0,']
    yield 'inactive', guarded, [
        'pixel_compare(r4, user_data[0], 14u)', 'join32_0 = p12 ? r28 : r0;', 'uint4(join32_0,']
    yield 'reuse', (*guarded, *vcc, *select(VCC)), ['(p36) ? 1u : 0u']
    yield 'saved-alias', (*guarded, *select(VCC)), ['(true) ? 1u : 0u']
    yield 'nand', (*init, *pair, *vcc, sop2(25, VCC, VCC, 6), *select(VCC)), [
        'bool p28 = !(p20 && p12);', '(p28) ? 1u : 0u']
    yield 'pair', (*init, *pair, save(8, 6), MOV1, restore(8), *select(6)), [
        'join28_0 = p12 ? r24 : r0;', '(p12) ? 1u : 0u']
    yield 'scalar', (scalar(4, 193, 129), sop2(10, 2, 129, 128), 0x7E000202), [
        'as_type<int>(4294967295u) < as_type<int>(1u)', 'p0 ? 1u : 0u', 'r8 = p4;']
    yield 'cselect', (scalar(9, 193, 129), sop2(11, 6, 126, 128), 0xBEEA0406, *select(VCC)), [
        '4294967295u >= 1u', 'p0 ? true : false', '(p4) ? 1u : 0u']
    yield 'scc', (MOV0, scalar(7, 129, 129), 0xBF850001, MOV1), [
        '1u != 1u', 'join16_0 = !p4 ? r12 : r0;']
    yield 'modified', (*init, *vcc, 0x020002F9, 0x16060601), ['(p12) ? (r4 ^ 0x80000000u) : r4']
    yield 'legacy', (*init, compare(3, 128, 1), 0x02000280), ['(p12) ? r4 : 0u']
    yield 'outer', (0xBE88047E, 0xBEFE0A7E, *guarded, restore(8)), ['join40_0 = p20 ? r36 : r8;']
    yield 'overwrite-scc', (scalar(6, 129, 129), sop2(30, 4, 128, 129), sop2(10, 2, 129, 128), 0x7E000202), [
        'bool p4 = 0u != 0u;', 'p4 ? 1u : 0u']
    yield 'mixed', (*init, *pair, *vcc, sop2(17, VCC, VCC, 6), *select(VCC)), [
        'bool p28 = p20 || p12;', '(p28) ? 1u : 0u']

    # A negative must reach the stated direct translation stop. Decode errors
    # or an incidental missing export do not satisfy it.
    for word in [6, 7]:
        overwrite = 0xBE800380 | word << 16
        yield f'overwrite{word}', (*init, *pair, overwrite, *select(6)), 'VCndmaskB32'
        yield f'clobber{word}', (*init, *nlt, save(6, VCC), overwrite, restore(6)), 'SMovB32'
    yield 'before', select(VCC), 'VCndmaskB32'
    yield 'before-scc', (MOV0, sop2(10, 2, 129, 128)), 'SCselectB32'
    yield 'before-save', (MOV0, save(6, VCC), restore(6)), 'SAndSaveexecB64'
    yield 'scalar-read', (*init, *pair, 0x7E000207), 'VMovB32'
    yield 'missing-restore', (*init, *nlt, save(6, VCC)), 'Exp'
    yield 'wrong-restore', (*init, *nlt, save(6, VCC), restore(8)), 'SMovB64'
    yield 'wrong-target', (*guarded[:-2], MOV1, MOV1, restore(VCC)), 'SCbranchExecz'
    yield 'divergent', (*init, *nlt, 0xBF860001, MOV1), 'SCbranchVccz'
    yield 'wave-scc', (*init, *nlt, save(6, VCC), restore(6), 0xBF840001, MOV1), 'SCbranchScc0'
    yield 'helper-bits', (MOV0, 0xBE88047E, 0xBEFE0A7E, *vcc, restore(8),
                          sop2(21, VCC, VCC, 126), 0xBF860001, MOV1), 'SCbranchVccz'
    yield 'memory-overwrite', (*init, *pair, 0xF42001C0, 0xFA000000, 0xBF8C0000, *select(6)), 'VCndmaskB32'
    yield 'nand-flag', (MOV0, *vcc, sop2(25, VCC, VCC, VCC), 0xBF860001, MOV1), 'SCbranchVccz'
    yield 'backedge', (MOV0, *vcc, 0xBF86FFFF), 'SCbranchVccz'
    yield 'partial', (*init, *sdwa(14, 1, 0, 0x86050000)), 'VCmpNltF32'
    yield 'odd', (*init, *sdwa(3, 128, 1, 0x06860000, 7)), 'VCmpLeF32'
    yield 'uninitialized', (*vcc, 0xBF860001, MOV1), 'Exp'
    yield 'conditional-position', (*vcc, 0xBF860001, 0x7E040281, 0x7E000302), 'VMovB32'
    yield 'conditional-load', (MOV0, *vcc, 0xBF860003, 0xF4240100, 0xFA000000, 0xBF8C0000), 'SBufferLoadDwordx2'
    yield 'nested', (*init, *nlt, save(6, VCC), save(8, VCC), restore(8), restore(6)), 'SAndSaveexecB64'
    yield 'conditional-scc', (MOV0, *vcc, 0xBF860001, scalar(6, 129, 128), sop2(10, 2, 129, 128)), 'SCselectB32'
    yield 'conditional-mask', (*init, *vcc, 0xBF860002, *pair, *select(6)), 'VCndmaskB32'


def run(probe, source):
    with tempfile.TemporaryDirectory() as directory:
        expected = {}
        paths = []
        for name, words, check in fixtures():
            path = Path(directory) / f'pixel-generated-{name}.bin'
            path.write_bytes(struct.pack(f'<{len(words)+len(END)}I', *words, *END))
            paths.append(path)
            expected[path.name] = check
        result = subprocess.run([probe, '--no-metal', *paths], text=True, capture_output=True, check=True)
    sources = dict(chunk.split('\n', 1) for chunk in result.stderr.split('@@')[1:])
    passed = rejected = 0
    for line in result.stdout.splitlines():
        row = line.split('\t')
        if row[0] != 'R' or row[2] != 'direct_msl':
            continue
        name, status, op = row[1], row[3], row[5]
        check = expected.pop(name)
        if isinstance(check, str):
            assert (status, op) == ('failed', check), (line, check)
            rejected += 1
        else:
            assert status == 'ok', line
            if source:
                for text in check:
                    assert text in sources[name], (name, text, sources[name])
            passed += 1
    assert not expected, expected.keys()
    print(f'{passed} translated, {rejected} rejected as expected, source checks {source}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--prepare', type=Path)
    mode.add_argument('--probe', type=Path)
    parser.add_argument('--source', action='store_true')
    args = parser.parse_args()
    if args.prepare:
        prepare(args.prepare)
    else:
        run(args.probe, args.source)
