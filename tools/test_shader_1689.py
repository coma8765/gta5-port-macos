"""Generated control flow only. Run with --probe PATH_TO_SHADER_PROBE."""
import argparse
from pathlib import Path
import struct
import subprocess
import tempfile

from test_shader_1660 import program
from test_shader_1662 import END, MOV0, MOV1, VCC, compare, mov, restore, save, scalar, sdwa, select, sop2


def check(probe, name, words, stop=None, contains=(), absent=(), primitive=False, decode_error=None):
    stage = 'primitive' if primitive else 'pixel'
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory) / f'{stage}-{name}.bin'
        path.write_bytes(struct.pack(f'<{len(words)}I', *words))
        args = [probe, '--no-metal', '--vertex-inspect' if primitive else '--pixel-inspect', '-']
        output = subprocess.check_output([*args, path], text=True)
    rows = {r[2]: r for line in output.splitlines() if (r := line.split('\t'))[0] == 'R'}
    if decode_error:
        assert rows['decode'][3] == 'failed' and decode_error in rows['decode'][-1], (name, rows)
        return
    assert rows['decode'][3] == 'ok', (name, rows)
    direct = rows['direct_msl']
    if stop:
        assert direct[3] == 'failed' and stop in direct[5:], (name, direct, stop)
    else:
        for phase in ('ir32', 'ir64', 'direct_msl'):
            assert rows[phase][3] == 'ok', (name, rows[phase])
    for value in contains:
        assert value in output, (name, value, direct)
    for value in absent:
        assert value not in output, (name, value)
    return output


def run(probe):
    def pixel(name, words, *args, **kwargs):
        check(probe, name, (*words, *END), *args, **kwargs)

    uniform = sdwa(13, 128, 0, 0x86860000)
    lane = compare(0xC2, 128, 2)
    pixel('shared', (MOV0, *uniform, 0xBF860002, 0xBF860001, MOV1),
          contains=['join24_0_16 = p4 ? r20 : r0;', 'join24_0 = p4 ? join24_0_16 : r0;'])
    pixel('arms', (*uniform, 0xBF860002, MOV0, 0xBF820001, MOV1),
          contains=['join24_0 = !p0 ? r20 : r12;'])
    pixel('nested', (MOV0, lane, save(6, VCC), save(8, VCC), MOV1, restore(8), restore(6)),
          contains=['join20_0_12 = p4 ? r16 : r0;', 'join24_0 = p4 ? join20_0_12 : r0;'])
    pixel('complement', (lane, save(6, VCC), 0xBF880001, MOV0, sop2(21, 126, 6, 126),
                         0xBF880001, MOV1, restore(6)), contains=['join28_0 = !p0 ? r24 : r12;'])
    pixel('replacement', (MOV0, *uniform, 0xBF860002, *uniform, *select(VCC)), 'VCndmaskB32')
    pixel('partial', (MOV0, *uniform, 0xBF860001, 0xBEEB0380, *select(VCC)), 'VCndmaskB32')
    pixel('unknown', (MOV0, lane, 0xBF860001, MOV1), 'SCbranchVccz')
    pixel('missing', (MOV0, lane, save(6, VCC)), 'Exp')
    pixel('crossed', (MOV0, lane, save(6, VCC), save(8, VCC), restore(6), restore(8)), 'SMovB64')
    pixel('middle', (MOV0, 0xBF820001, *mov(1, 3)), 'SBranch')
    pixel('back', (MOV0, 0xBF82FFFE), 'SBranch')
    pixel('crossing', (MOV0, *uniform, 0xBF860001, 0xBF860001, MOV1), 'SCbranchVccz')
    pixel('packing', (0xD7690000, 128 | 129 << 9, *uniform, 0xBF860002,
                      0xD76A0000, 128 | 129 << 9), 'Exp')
    pixel('dead', (MOV0, 0xBF820002, 0xF4240100, 0xFA000000), absent=['[[buffer('])
    pixel('empty-exec', (MOV0, save(6, 128), 0xBF880002, 0xF4240100, 0xFA000000, restore(6)),
          absent=['[[buffer('])
    pixel('unresolved', (MOV0, lane, save(6, VCC), 0xBF880002, 0xF4240100, 0xFA000000,
                         restore(6)), 'SBufferLoadDwordx2')
    wave = [scalar(6, 128, 129), sop2(11, 20, 126, 128), sop2(17, VCC, 20, 20)]
    check(probe, 'wave', program(wave + [0xBF860001, 0x7E0A0308]), primitive=True)
    check(probe, 'divergent', program([compare(0xC2, 128, 5), 0xBF860001, 0x7E0A0308]),
          'SCbranchVccz', primitive=True)
    print('18 generated control-flow checks passed')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--probe', required=True)
    run(parser.parse_args().probe)
