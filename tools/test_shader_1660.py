"""Generated NGG dataflow checks. Run with --probe PATH_TO_SHADER_PROBE."""
import argparse
from pathlib import Path
import struct
import subprocess
import tempfile


END = 0xBF810000
EXPORT_WAIT = 0xBF8CFF0F
LOAD_WAIT = 0xBF8CC07F
POSITION = [0xF80008CF, 0x08050805]
PARAM = [0xF800020F, 0x05080508]
CONNECT = [0xF8000941, 0]


def sop(op, dst, a, b):
    return op | dst << 16 | b << 8 | a


def mov(dst, src):
    return 0xBE800300 | dst << 16 | src


def bfe(dst, src, offset, width, signed=False):
    return [sop(0x94000000 if signed else 0x93800000, dst, src, 255), width << 16 | offset]


def program(body, temp=16, reverse=False, position_first=False, exports=None):
    # Same count fields, with independent issue order, registers and M0 routing.
    prim = bfe(temp+1, 3, 8, 8)
    vertex = [sop(0x87000000, temp, 3, 255), 255]
    if reverse:
        counts = [mov(2, 3)] + prim + bfe(temp, 2, 0, 8)
        request = [sop(0x8F000000, temp+2, temp+1, 128+44),
                   sop(0x88000000, temp+2, temp, temp+2), mov(124, temp+2)]
    else:
        counts = vertex + prim
        request = [sop(0x8F000000, temp+2, temp+1, 128+12),
                   sop(0x88000000, 124, temp+2, temp)]

    def lanes(count):
        return [sop(0x81800000, temp+2, 192, count), sop(0x90800000, 126, 193, temp+2)]

    first = lanes(temp+1) + CONNECT
    second = lanes(temp) + body + (POSITION if exports is None else exports)
    if position_first:
        first, second = second, first
    return counts + request + [0xBF900009] + first + [EXPORT_WAIT] + second + [END]


def fixtures():
    # Read the second word of a completed raw load. Reuse the high and low
    # VCC words independently and overwrite SCC after materializing the mask.
    load = [0xF4040000 | 12 << 6 | 4, 0xFA000010]
    compare = [0xBF060000 | 106 << 8 | 128]
    select = [sop(0x85800000, 20, 126, 128)]
    choose = [0xD5010005, 264 | 261 << 9 | 20 << 18]
    chain = load + [LOAD_WAIT] + bfe(106, 13, 9, 6) + [sop(0x87000000, 107, 13, 131)]
    shift = [sop(0x8F000000, 106, 107, 163)]
    mask = chain + compare + select
    cmp_vcc = [0x7D840000 | 5 << 9 | 130]
    save = [0xBE80246A | 22 << 16]
    restore = [0xBEFE0400 | 22]
    write = [0x7E000200 | 5 << 17 | 264]
    guarded = cmp_vcc + save + [0xBF880001] + write + restore
    pair = [mov(24, 129), mov(25, 193)]
    arithmetic = [0xD76D0005, 261 | 264 << 9 | 130 << 18,
                  0xD5690008, 261 | 133 << 9, 0x10000000 | 5 << 17 | 8 << 9 | 242]
    good = {
        "control": program([]),
        "xyz-param": program([], exports=POSITION + [0xF8000207, PARAM[1]]),
        "relocated": program(mask + shift + choose, temp=32, reverse=True, exports=POSITION + PARAM),
        "natural": program(mask + shift + choose, exports=POSITION + PARAM),
        "position-first": program(write, position_first=True),
        "signed": program([0xB000FF81] + bfe(0, 0, 3, 5, True) + [0x7E0A0A00]),
        "whole-word": program([mov(0, 193)] + bfe(0, 0, 0, 32)),
        "bit31": program([mov(0, 193)] + bfe(0, 0, 31, 1)),
        "save-restore": program(guarded),
        "exec-copy": program([0xBE96047E] + restore),
        "arithmetic": program(arithmetic),
        "scalar-select": program(chain + compare + [sop(0x85000000, 4, 106, 107), 0x7E0A0204]),
        "reverse-select": program(chain + compare + [sop(0x85800000, 20, 128, 126)] + choose),
        "copy-mask": program(cmp_vcc + [0xBE94046A] + choose),
        "compare-float": program([0x7C0C0000 | 5 << 9 | 242, 0x020A1105]),
        "compare-greater": program([0x7D8800F9 | 5 << 9, 0x06869482] + choose),
        "compare-ne": program([0x7D8A00F9 | 5 << 9, 0x06869481] + choose),
        "sdwa-float": program([mov(1, 242), mov(2, 244), 0x060A04F9, 0x86860601]),
        "right-or": program([mov(1, 193), sop(0x90000000, 1, 1, 163),
                             sop(0x88000000, 1, 1, 129), 0x7E0A0201]),
        "not-equal": program(chain + [0xBF076A80] + select + choose),
        "other-pending": program(chain + [0xF4000004, 0xFA000000] + compare + select + choose + [LOAD_WAIT]),
    }
    for n in (0, 31, 32, 63, 64):
        good[f"pair-{n}"] = program(pair + [sop(0x8F800000, 24, 24, 128+n), 0x7E0A0219])

    bad = {
        "undefined-scalar": program(bfe(0, 1, 1, 1)),
        "undefined-vector": program([0x7E0A0200 | 265]),
        "undefined-scc": program(select + choose),
        "zero-width": program([mov(0, 129)] + bfe(0, 0, 1, 0)),
        "overflow": program([mov(0, 129)] + bfe(0, 0, 31, 2)),
        "reserved-range": program([mov(0, 129)] + bfe(0, 0, 32, 1)),
        "pending-use": program(load + bfe(106, 13, 1, 1) + [LOAD_WAIT]),
        "pending-clobber": program(load + [mov(13, 128), LOAD_WAIT]),
        "pending-pair": program(load + [0xBE8C047E, LOAD_WAIT]),
        "predicate-clobber": program(cmp_vcc + [mov(107, 129), 0x020A1105]),
        "partial-sdwa": program([mov(1, 242), mov(2, 244), 0x060A04F9, 0x86860501]),
        "stale-low": program(mask + [mov(20, 128)] + choose),
        "stale-high": program(mask + [mov(21, 128)] + choose),
        "stale-load": program(mask + [0xF4000004 | 21 << 6, 0xFA000000, LOAD_WAIT] + choose),
        "stale-descriptor": program([mov(9, 128)] + load + [LOAD_WAIT]),
        "predicate-as-word": program(mask + [mov(1, 20)]),
        "odd-mask": program(chain + compare + [sop(0x85800000, 21, 126, 128)]),
        "stale-save": program([0xBE96047E, mov(23, 129)] + restore),
        "predicated-load": program(cmp_vcc + save + [0xBF880003] + load + [LOAD_WAIT] + restore),
        "unproven-restore": program(cmp_vcc + [0xBEFE046A]),
        "wrong-branch": program(cmp_vcc + save + [0xBF880002] + write + restore),
        "partial-lanes": program(cmp_vcc + save + [0x7E020281] + restore + [0x7E0A0301]),
        "unrestored": program(cmp_vcc + save + write),
        "unbound-pair": program([sop(0x8F800000, 0, 8, 129)]),
        "incomplete-pair": program([mov(24, 129), sop(0x8F800000, 0, 24, 129)]),
        "connectivity": program([0x7E000281], position_first=True),
        "stale-count": program([mov(17, 128)], position_first=True),
        "partial-position": program([], exports=[0xF80008C7, POSITION[1]]),
        "xz-param": program([], exports=POSITION + [0xF8000205, PARAM[1]]),
        "secondary-position": program([], exports=[0xF80000D4, POSITION[1]] + POSITION),
        "missing-position": program([], exports=[]),
        "wrong-request": program([]),
        "missing-wait": program([], position_first=True),
    }
    bad["wrong-request"][5] ^= 1
    bad["missing-wait"].remove(EXPORT_WAIT)
    return good, bad


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", required=True, type=Path)
    args = parser.parse_args()
    good, bad = fixtures()
    with tempfile.TemporaryDirectory() as tmp:
        expected = {}
        for group, status in ((good, "ok"), (bad, "failed")):
            for label, words in group.items():
                path = Path(tmp) / f"primitive-{label}.bin"
                path.write_bytes(struct.pack(f"<{len(words)}I", *words))
                expected[path.name] = status
        result = subprocess.run([args.probe, "--no-metal", *sorted(Path(tmp).glob("*.bin"))],
                                check=True, capture_output=True, text=True)
        for line in result.stdout.splitlines():
            row = line.split("\t")
            if row[0] != "R":
                continue
            if row[2] == "decode" and row[3] != "ok":
                raise AssertionError(line)
            if row[2] == "direct_msl" and row[3] != expected.pop(row[1]):
                raise AssertionError(line)
        if expected:
            raise AssertionError(f"missing direct translation results for {list(expected)}")
    print(f"{len(good)} translated, {len(bad)} rejected")


if __name__ == "__main__":
    main()
