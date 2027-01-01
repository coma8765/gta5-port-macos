"""Generated stage checks for the offline shader graph. No device or capture needed."""
import argparse

from test_shader_1660 import EXPORT_WAIT, PARAM, POSITION, LOAD_WAIT, bfe, mov, program, sop
from test_shader_1662 import END, VCC, compare, restore, save, sdwa, select, sop2
from test_shader_1689 import check


def run(probe):
    def pixel(name, words, *args, **kwargs):
        check(probe, name, [*words, *END], *args, **kwargs)

    def vertex(name, words, *args, exports=None, **kwargs):
        check(probe, name, program(words, exports=exports), *args, primitive=True, **kwargs)

    # Two independent transfers. The first partial wait releases v5 but
    # keeps v9 pending. Position and parameter exports see distinct values.
    xy = [0xE0042000, 0x80030505]
    xyz = [0xE0082000, 0x80030908]
    vm = 0xBF8C3F70
    after = [*POSITION, EXPORT_WAIT, vm, 0x7E0A0309, *PARAM]
    vertex('late-param', xy + xyz + [vm | 1], exports=after,
           contains=['word56_0', 'word64_2', 'uint r0 = word64_0;'], absent=['word64_3'])
    vertex('early-param', xy + xyz + [vm | 1], 'VMovB32', exports=POSITION + [0x7E0A0309] + PARAM)
    # A live descriptor control selected from two valid definitions.
    load = [0xF4080304, 0xFA000000, LOAD_WAIT]
    choose = [0xBF06800C, sop(0x85000000, 15, 15, 255), 0x4DFAC]
    offset = bfe(20, 12, 0, 8)
    vertex('offset', load + offset + choose + [0xE0042000, 0x14030505, vm],
           contains=['word', 'shape0.y'])
    vertex('unready-offset', load[:-1] + offset, 'SBfeU32')
    # All four sampler words have checked producers.
    sampler = [0xB0280092, 0x92290C8C | 0x8000, 0x8F2A9885, mov(43, 128)]
    tex = [0x7E0802F0, 0x7E0A02F0, 0xF09C0108, 0x01400004, vm]
    pixel('sampler', sampler + tex, contains=['image0.sample(state0'])
    pixel('missing-sampler-word', sampler[:-1] + tex, 'ImageSample')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--probe', required=True)
    run(parser.parse_args().probe)
