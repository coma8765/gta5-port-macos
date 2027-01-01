"""Generated offline controls. The archive_memory test covers binding."""
import argparse
from pathlib import Path
import struct
import subprocess
import tempfile

from test_shader_1661 import NGG, VM, LGKM, UV, XY, END
from test_shader_1662 import compare, save, restore, VCC, mov

OFFSET = [0xF0DC0A0A, 0x00400009, 0x0504]  # GA, packed v9 followed by v4,v5
IMAGE = [0xF0000A08, 4]
FORMAT = [0xE00C2004, 0x80030004]  # s12:15, index v4, byte offset 4
ZERO = 0x7E000280
COPY = 0x7E100300  # v8 = v0


def guarded(body):
    return [compare(14, 260, 5), save(20, VCC), 0xBF880000 | len(body), *body, restore(20)]


def cases():
    # A list checks generated expressions. A string specifies the exact
    # rejecting operation, optionally followed by a required diagnostic.
    width, height, both = 0xF0380108, 0xF0380208, 0xF0380308
    # VADDR aliases VDATA. A Y-only result must land in v0, XY in v0:1.
    for label, opcode, axis in [('width', width, 'width'), ('height', height, 'height')]:
        yield 'query-' + label, [ZERO, opcode, 0, VM, COPY], [
            'texture2d<float> image0', f'uint r16 = image0.get_{axis}(0u);']
    pair = [ZERO, both, 0]
    yield 'query-xy', [*pair, VM, COPY, COPY | 1], [
        'uint r16 = image0.get_width(0u);', 'uint r20 = image0.get_height(0u);']
    yield 'query-early', [*pair, VM | 1, COPY | 1, VM], 'VMovB32'
    yield 'query-overwrite', [*pair, ZERO, VM], 'VMovB32'
    yield 'query-reuse', [*pair, VM, height, 0, VM], 'ImageGetResinfo:mip zero'
    yield 'query-nonzero', [ZERO | 1, width, 0, VM], 'ImageGetResinfo:mip zero'
    yield 'query-invalid', [*mov(0, 0xffffffff), width, 0, VM], 'ImageGetResinfo:mip zero'
    yield 'query-undefined', [width, 4, VM], 'ImageGetResinfo'
    yield 'query-volume', [ZERO, 0xF0380110, 0, VM], 'ImageGetResinfo'
    yield 'query-depth', [ZERO, 0xF0380408, 0, VM], 'ImageGetResinfo'
    yield 'query-stale', [ZERO, 0xBE820380, width, 0, VM], 'ImageGetResinfo'
    load = [ZERO, 0xF40C1808, 0xFA000020]  # s96:103
    yield 'query-unbound', [ZERO, width, 0x180000, VM], 'ImageGetResinfo'
    yield 'query-pending', [*load, width, 0x180000, VM], 'ImageGetResinfo'
    yield 'query-loaded', [*load, LGKM, width, 0x180000, VM], ['image0.get_width(0u)']

    setup = [*UV, *mov(9, 0x013f)]
    yield 'offset', [*setup, *OFFSET, VM], [
        'floor(float2(as_type<float>(r0), as_type<float>(r4)) * float2(texel16Size))',
        'texel16Origin += int2((uint2(r8, r8 >> 8u) & 63u) ^ 32u) - 32;',
        'image0.read(uint2(clamp(texel16Origin, int2(0), texel16Size - 1)), 0u)',
        'as_type<uint>(texel16.y)']
    yield 'offset-lod', [*setup, 0xF0D00108, 0x00400009, VM], 'ImageSample:offset sample mode'
    yield 'missing-offset', [*UV, *OFFSET, VM], 'ImageSampleLzO'
    yield 'missing-y', [*setup, *OFFSET[:2], 0x0704, VM], 'ImageSampleLzO'
    yield 'stale-image', [*setup, 0xBE820380, *OFFSET, VM], 'ImageSampleLzO:modified image'
    yield 'stale-sampler', [*setup, 0xBE880380, *OFFSET, VM], 'ImageSampleLzO:modified sampler'
    yield 'guarded', [*setup, ZERO, *guarded([*OFFSET, VM])], [
        '? image0.read(', ': float4(0.0f)', '? as_type<uint>(texel32.y) : r16']
    yield 'guarded-undefined', [*setup, *guarded([*OFFSET, VM])], 'Exp'
    yield 'wait-inside', [*UV, *IMAGE, *guarded([VM, COPY]), VM], ['uint r32 = as_type<uint>(texel8.y)']
    yield 'wait-skipped', [*UV, *IMAGE, *guarded([VM, COPY]), COPY, VM], 'VMovB32'
    yield 'wait-partial', [*UV, *IMAGE, 0xF0000108, 0x604, VM | 1, COPY, VM], [
        'as_type<uint>(texel8.y)']
    yield 'wait-newest', [*UV, *IMAGE, 0xF0000108, 0x604, VM | 1, 0x7E100306, VM], 'VMovB32'
    mixed = [*XY, *FORMAT, 0xF0000108, 0x604]
    yield 'mixed', [*mixed, VM, COPY], ['r0 < shape0.y', 'data0[r0 * shape0.x + 4u] : 0u']
    yield 'mixed-partial', [*mixed, VM | 1, COPY, VM], ['data0[r0 * shape0.x + 4u]']
    yield 'mixed-pending', [*mixed, VM | 1, 0x7E100306, VM], 'VMovB32'
    reverse = [*XY, 0xF0000108, 0x604, *FORMAT, VM | 1]
    yield 'reverse-mixed', [*reverse, 0x7E100306, VM], ['image0.read(']
    yield 'reverse-pending', [*reverse, COPY, VM], 'VMovB32'
    yield 'load', [*XY, *IMAGE, VM, 0x7E000301], ['image0.read(xy8, 0u)', 'as_type<uint>(texel8.w)']
    yield 'msaa', [*XY, 0x7E0C0280, 0xF0000130, 4, VM], 'ImageLoad:multisample'
    yield 'array', [*UV, 0x7E0C0280, 0x7E0E0280, 0xF0900718, 0x00400004, VM], 'ImageSample:array'
    yield 'lod', [*UV, 0x7E0C0280, 0xF0900108, 0x00400004, VM], ['level(as_type<float>(r8))']
    implicit = [*UV, 0xF0800108, 0x00400004, VM]
    yield 'implicit', [0xBE98047E, 0xBEFE0A7E, *implicit, restore(24)], ['image0.sample(state0,']
    yield 'no-wqm', implicit, 'ImageSample:implicit derivatives'
    init = [ZERO | n << 17 for n in range(4)]
    for name, before, body, expected in [
            ('mask', init, [*FORMAT, VM], []),
            ('arm-local', init[:-1], [*FORMAT, VM], []),
            ('old-lane', init[:-1], [*FORMAT, VM], 'VMovB32'),
            ('pending', init, [*FORMAT, COPY, VM], 'VMovB32')]:
        region = [0x7D840000 | 5 << 9 | 130, save(22, VCC), 0xBF880000 | len(body),
                  *body, restore(22)]
        if name == 'old-lane':
            # v3 lacks a reaching definition on the skipped path. Reading
            # it after the join must fail even though the arm can use it.
            region.append(COPY | 3)
        yield 'primitive-' + name, [*NGG, *XY, *before, *region], expected


def run(probe, folder):
    passed = failed = 0
    for name, body, expected in cases():
        vertex = name.startswith('primitive-')
        path = folder / ((name if vertex else 'pixel-' + name) + '.bin')
        words = [*body, 0xF80008CF if vertex else 0xF800180F, 0, END]
        path.write_bytes(struct.pack(f'<{len(words)}I', *words))
        inspect = [] if vertex else ['--pixel-inspect', '-']
        output = subprocess.check_output([probe, '--no-metal', *inspect, path], text=True)
        lines = (line.split('\t') for line in output.splitlines())
        rows = {row[2]: row for row in lines if row[0] == 'R'}
        result = rows.get('direct_msl', [])
        if isinstance(expected, str):
            op, _, why = expected.partition(':')
            assert result[3:4] == ['failed'] and result[5] == op and why in result[-1], (name, rows)
            if name == 'wait-skipped':
                assert result[4] == '40', result
            failed += 1
        else:
            assert result[3:4] == ['ok'] and rows['metal'][3] == 'skipped', (name, rows)
            for part in expected:
                assert part in output, (name, part, output)
            if name == 'load' or name.startswith('query-'):
                assert 'sampler ' not in output
            if name == 'implicit':
                assert 'level(' not in output
            passed += 1
    print(f'{passed} translated, {failed} rejected at the expected operation')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--probe', required=True, type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as folder:
        run(args.probe.resolve(), Path(folder))
