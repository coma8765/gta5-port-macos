"""Generated offline controls. The archive_memory test covers binding."""
import argparse

from test_shader_1662 import END, MOV0, VCC, compare, restore, save, scalar, sop2
from test_shader_1689 import check


WAIT = 0xBF8CC07F
RAW = (0xF4080100, 0xFA000010)  # s4:7 from s0:1 + 16
BUFFER = (0xF4240202, 0xFA000008)  # s8:9 from s4:7 + 8
READ4 = 0x7E000204
READ8 = 0x7E000208


def guarded(words, mask=126):
    return (save(12, mask), 0xBF880000 | len(words), *words, restore(12))


def run(probe):
    def pixel(name, words, *args, **kwargs):
        check(probe, name, (*words, *END), *args, **kwargs)

    pixel('active', (*guarded(RAW), WAIT, READ4), contains=['r24 = b0[0];'])
    pixel('wait-inside', (*guarded((*RAW, WAIT)), READ4), contains=['r24 = b0[0];'])
    pixel('skipped', (0xBE840381, *guarded(RAW, 128), READ4),
          contains=['r24 = 1u;'], absent=['[[buffer('])
    pixel('skipped-pending', (*RAW, *guarded((WAIT,), 128), READ4), 'VMovB32')
    pixel('stale', (0xBE840381, *guarded(RAW), READ4), 'VMovB32')
    pixel('overwrite', (*guarded(RAW), 0xBE840381, WAIT, READ4), 'SMovB32')
    pixel('reload', (*guarded(RAW), *RAW, WAIT, READ4), 'SLoadDwordx4')
    pixel('wrong-wait', (*guarded(RAW), WAIT | 0x100, READ4), 'VMovB32')
    pixel('descriptor', (0xBE810381, *guarded(RAW), WAIT, READ4), 'SLoadDwordx4',
          contains=['unsupported pixel scalar dataflow'])
    pixel('child', (*guarded((*RAW, WAIT, *BUFFER)), WAIT, READ8), contains=['b1[0]'])
    pixel('short-parent', (*guarded((0xF4040100, RAW[1], WAIT, *BUFFER)), WAIT, READ8),
          'SBufferLoadDwordx2')
    pixel('pending-parent', (*guarded((*RAW, *BUFFER)), WAIT, READ8), 'SBufferLoadDwordx2')
    pixel('mismatch', (save(12, 126), 0xBF880002, *RAW, restore(14), WAIT, READ4), 'SCbranchExecz')
    pixel('clobber', (*guarded((0xF4080300, RAW[1])), WAIT, MOV0), 'SLoadDwordx4')
    pixel('unknown', (compare(0xC2, 128, 2), *guarded(RAW, VCC), WAIT, READ4),
          'SLoadDwordx4', contains=['unproven pixel scalar read path'])
    pixel('dynamic', (scalar(6, 2, 129), 0xBF840002, *RAW, WAIT, READ4),
          'SLoadDwordx4', contains=['unproven pixel scalar read path'])
    pixel('inactive-scc', (scalar(6, 128, 129), 0xBF840002, *RAW, MOV0), absent=['[[buffer('])
    pixel('active-scc', (scalar(6, 129, 129), 0xBF840002, *RAW, WAIT, READ4), contains=['b0[0]'])
    pixel('active-select', (scalar(7, 128, 129), sop2(11, VCC, 126, 128),
                            *guarded(RAW, VCC), WAIT, READ4), contains=['b0[0]'])
    pixel('active-else', (scalar(7, 129, 129), 0xBF840002, MOV0, 0xBF820002,
                          *RAW, WAIT, READ4), contains=['b0[0]'])
    pixel('skip-else', (scalar(7, 128, 129), 0xBF840002, MOV0, 0xBF820002, *RAW),
          absent=['[[buffer('])
    pixel('skip-complement', (save(12, 126), 0xBF880004, *RAW, WAIT, READ4,
                              sop2(21, 126, 12, 126), 0xBF880002, *BUFFER, restore(12)),
          contains=['uint4(r20,'], absent=['b1 [[buffer('])
    pixel('uncertain-outer', (scalar(6, 2, 129), 0xBF840005, *guarded(RAW), WAIT, READ4),
          'SLoadDwordx4', contains=['unproven pixel scalar read path'])
    pixel('conditional-retire', (*RAW, scalar(6, 2, 129), 0xBF840001, WAIT, READ4), 'SWaitcnt')
    for n, count in enumerate((1, 2, 4, 8, 16)):
        for buffer in (False, True):
            load = (0xF4000400 | buffer << 21 | n << 18, 0xFA000000)
            pixel(f'width-{buffer}-{count}', (*guarded(load), WAIT, 0x7E000210 + count-1),
                  contains=[f'b0[{count-1}]'])
    print('34 generated guarded-read checks passed')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--probe', required=True)
    args = parser.parse_args()
    run(args.probe)
