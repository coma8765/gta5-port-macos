"""Generated unguarded SMEM checks. Run with --probe PATH_TO_SHADER_PROBE."""
import argparse
from pathlib import Path
import struct
import subprocess
import tempfile

from test_shader_1660 import LOAD_WAIT, mov, program, sop
from test_shader_1666 import END


def load(dst, base, offset=125, displacement=0, opcode=2):
    return [0xF4000000 | opcode << 18 | dst << 6 | base // 2,
            offset << 25 | (displacement & 0x1fffff)]


def fixtures():
    wait = [LOAD_WAIT]
    source = load(24, 8, opcode=0)
    for reg in (9, 106, 107):
        index = [sop(0x87000000, reg, 24, 131), sop(0x8F000000, reg, reg, 132)]
        yield f"primitive-index-{reg}", program(source + wait + index + load(0, 12, reg, 4) + wait), None
        pixel = load(106, 0, opcode=8) + wait + [sop(0x93000000, reg, 106, 144),
                                                sop(0x81000000, reg, reg, 132)]
        yield f"pixel-index-{reg}", pixel + load(12, 4, reg, -4, 10) + wait + [0x7E00020C, *END], None

    compare = [0x7D840000 | 5 << 9 | 130]
    pair = load(106, 8, opcode=9)
    choose = [0xD5010005, 264 | 261 << 9 | 106 << 18]
    yield "primitive-replace", program(compare + pair + wait + [0x7E0A026B]), None
    yield "primitive-pointer", program(pair + wait + load(0, 106) + wait), None
    yield "primitive-pending-pointer", program(pair + load(0, 106) + wait), "SLoadDwordx4"
    yield "primitive-stale", program(compare + pair + wait + choose), "VCndmaskB32"
    yield "primitive-mask", program(compare + load(0, 12, 106) + wait), "SLoadDwordx4"
    yield "primitive-pending", program(source + load(0, 12, 24) + wait), "SLoadDwordx4"
    yield "primitive-unknown", program(load(0, 12, 55) + wait), "SLoadDwordx4"
    yield "primitive-cross", program(load(106, 8) + wait), "SLoadDwordx4"
    yield "primitive-unaligned", program([mov(7, 132)] + load(0, 12, 7, 2) + wait), "SLoadDwordx4"
    yield "pixel-stale", [0x7E000280, 0x7C0600F0, *pair, LOAD_WAIT, 0x02020080, *END], "VCndmaskB32"
    yield "pixel-system-offset", load(12, 0, 8, 0, 10) + wait + [
        mov(124, 8), 0x7E00020C, *END], "SMovB32"
    yield "pixel-pending", load(106, 0, opcode=8) + load(12, 4, 106, 0, 10) + wait + [
        0x7E00020C, *END], "SBufferLoadDwordx4"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", required=True, type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        expected = {}
        for name, words, failure in fixtures():
            path = Path(tmp) / (name + ".bin")
            path.write_bytes(struct.pack(f"<{len(words)}I", *words))
            expected[path.name] = ("failed", failure) if failure else ("ok", "")
        result = subprocess.run([args.probe, "--no-metal", *sorted(Path(tmp).glob("*.bin"))],
                                check=True, capture_output=True, text=True)
        for line in result.stdout.splitlines():
            row = line.split("\t")
            if row[0] == "R" and row[2] == "direct_msl":
                if (row[3], row[5]) != expected.pop(row[1]):
                    raise AssertionError(line)
        if expected:
            raise AssertionError(f"missing results for {list(expected)}")
    print("SMEM translation and rejection checks passed")


if __name__ == "__main__":
    main()
