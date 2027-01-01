"""Generated graphics resource checks for #1661 and #1665. Run with --probe FILE."""
import argparse
from pathlib import Path
import struct
import subprocess
import tempfile

END = 0xBF810000
LGKM = 0xBF8CC07F
VM = 0xBF8C3F70
XY = [0x7E080281, 0x7E0A0281]  # v4:5 = (1, 1)
UV = [0x7E0802F0, 0x7E0A02F0]  # v4:5 = (.5, .5)
# Generated NGG allocation and primitive export, temporaries s20:22.
NGG = [0x8714FF03, 255, 0x9395FF03, 0x80008, 0x8F168C15, 0x887C1416,
       0xBF900009, 0x819615C0, 0x90FE16C1, 0xF8000941, 0, 0xBF8CFF0F,
       0x819614C0, 0x90FE16C1]


def cases():
    def pixel(*body, result=0):
        return [*body, 0xF800180F, result, END]

    def primitive(*body, result=0):
        return [*NGG, *body, 0xF80008CF, result, END]

    image = [0xF0000A08, 4]  # image_load v[0:1], v[4:5], s[0:7], GA
    sample = [0xF09C0108, 0x00400004]
    indirect = [0xF40C1808, 0xFA000020, 0xF4081908, 0xFA000050]  # overlaps s96:103
    loaded = [0xF40C1808, 0xFA000020, 0xF4081408, 0xFA000050]  # s96:103, s80:83
    high = [0xF09C0108, 0x02980004]
    read = [0xE030200C, 0x80020004]  # index v4, word 3
    yield 'pixel-mask', pixel(*XY, *image, VM, result=0x01000100), None
    yield 'pixel-image-nsa', pixel(*XY, 0xF000010A, 5, 4, VM), None
    yield 'pixel-image-no-wait', pixel(*XY, *image, VM | 1, 0x7E0C0300, VM), 'VMovB32'
    yield 'pixel-image-dimension', pixel(*XY, 0xF0000110, 4, VM), 'ImageLoad'
    yield 'pixel-image-nsa-pad', pixel(*XY, 0xF000010A, 4, 0x105, VM), 'ImageLoad'
    yield 'pixel-index-offset', pixel(*XY, *read, VM), None
    yield 'pixel-index-indirect', pixel(0xF4080208, 0xFA000030, LGKM, *XY, *read, VM), None
    yield 'pixel-index-pending', pixel(0xF4080208, 0xFA000030, *XY, *read, LGKM, VM), 'BufferLoadDword'
    yield 'pixel-index-offen', pixel(*XY, read[0] | 0x1000, read[1], VM), 'BufferLoadDword'
    yield 'pixel-index-unaligned', pixel(*XY, read[0] | 2, read[1], VM), 'BufferLoadDword'
    yield 'pixel-index-soffset', pixel(*XY, read[0], read[1] | 0x01000000, VM), 'BufferLoadDword'
    yield 'pixel-overwrite', pixel(*XY, *read, 0x7E000280, VM), 'VMovB32'
    # vmcnt(1) frees the earlier buffer destination, but the newer image
    # result must remain pending. Both families share VM_CNT.
    yield 'pixel-mixed-partial', pixel(*XY, *read, image[0], 0x604, VM | 1,
                                       0x7E100300, VM), None
    yield 'pixel-mixed-newest', pixel(*XY, *read, image[0], 0x604, VM | 1,
                                      0x7E100306, VM), 'VMovB32'
    yield 'primitive-mask', primitive(*XY, image[0], 0x20004, VM, result=0x01000100), None
    for name, op, width in [('x', 0, 1), ('xyzw', 3, 4), ('one', 12, 1),
                            ('two', 13, 2), ('three', 15, 3), ('four', 14, 4)]:
        result = sum((n % width) << (8*n) for n in range(4))
        yield 'primitive-' + name, primitive(0xE0002000 | op << 18, 0x80020005,
                                             VM, result=result), None
    yield 'primitive-pending', primitive(*XY, *read, LGKM), 'Exp'
    yield 'primitive-system', primitive(*XY, read[0], 0x80000004, VM), 'BufferLoadDword'
    yield 'pixel-direct', pixel(*UV, *sample, VM), None
    yield 'pixel-short-bank', pixel(0xBEFC0308, *UV, *sample, VM), 'ImageSample'
    yield 'pixel-loaded', pixel(*UV, *loaded, LGKM, *high, VM), None
    yield 'pixel-reuse', pixel(*UV, *loaded, LGKM, *high, VM, loaded[0], 0xFA000080,
                               LGKM, *high, VM), None
    yield 'pixel-sampler-high', pixel(*UV, 0xF4081908, 0xFA000010, LGKM,
                                      sample[0], 0x03200004, VM), None
    yield 'pixel-stale', pixel(*UV, *loaded, LGKM, 0xBEE20380, *high, VM), 'ImageSample'
    yield 'pixel-no-lgkm', pixel(*UV, *loaded, LGKM | 256, *high, VM), 'ImageSample'
    yield 'pixel-smem-vcc-cross', pixel(*UV, 0xF4081A08, 0xFA000000, LGKM, *sample, VM), 'SLoadDwordx4'
    yield 'pixel-stale-sampler', pixel(*UV, *loaded, LGKM, 0xBED30380, *high, VM), 'ImageSample'
    yield 'pixel-smem-alias', pixel(*UV, *indirect, LGKM, *high, VM), 'SLoadDwordx4'
    yield 'pixel-overlap', pixel(*UV, sample[0], 0x00200004, VM), 'ImageSample'
    yield 'pixel-missing', pixel(*UV, *high, VM), 'ImageSample'
    yield 'pixel-implicit', pixel(0xBEEA047E, 0xBEFE0A7E, *UV, 0xF0800108,
                                  sample[1], VM, 0xBEFE046A), None
    yield 'pixel-no-wqm', pixel(*UV, 0xF0800108, sample[1], VM), 'ImageSample'
    yield 'pixel-explicit', pixel(*UV, 0x7E0C0280, 0xF0900108, sample[1], VM), None
    yield 'pixel-lod-nsa', pixel(*UV, 0x7E120280, 0xF090010A, sample[1], 0x0905, VM), None
    yield 'pixel-no-lod', pixel(*UV, 0xF090010A, sample[1], 0x0905, VM), 'ImageSample'
    for channel in range(4):
        yield f'pixel-gather-{channel}', pixel(*UV, 0xF11C0008 | 256 << channel, sample[1],
                                                VM, result=0x03020100), None
    yield 'pixel-offset', pixel(0x7E0602FF, 0x013F, *UV, 0xF15C0808, 0x00400003,
                                VM, result=0x03020100), None
    yield 'pixel-no-offset', pixel(*UV, 0xF15C0808, 0x00400001, VM), 'ImageGather4LzO'
    yield 'pixel-gather-volume', pixel(*UV, 0x7E0C0280, 0xF11C0110, sample[1], VM), 'ImageGather4Lz'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--probe', type=Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as folder:
        expected = {}
        for name, code, stop in cases():
            path = Path(folder, name + '.bin')
            path.write_bytes(struct.pack(f'<{len(code)}I', *code))
            expected[path.name] = ('failed', stop) if stop else ('ok', '')
        report = subprocess.run([args.probe.resolve(), '--no-metal',
                                 *(Path(folder, f) for f in expected)],
                                check=True, text=True, stdout=subprocess.PIPE)
        actual = {}
        for line in report.stdout.splitlines():
            fields = line.split('\t')
            if fields[0] == 'R' and fields[2] == 'direct_msl':
                actual[fields[1]] = fields[3], fields[5]
        errors = [f'{f}: expected {v}, got {actual.get(f)}'
                  for f, v in expected.items() if actual.get(f) != v]
        if errors:
            raise SystemExit('\n'.join(errors))
        passed = sum(result[0] == 'ok' for result in actual.values())
        print(f'{passed} translated, {len(actual)-passed} rejected at the expected operation')


if __name__ == '__main__':
    main()
