"""Generated pixel ALU checks. Run with python3 -B tools/test_shader_1666.py --probe FILE.

The standard --no-metal probe checks acceptance and the exact rejection site.
Expected uint results refer to v0 at export. Use --assertions FILE to generate
C++23 compile-time checks for the expressions returned by --pixel-inspect.
"""
import argparse
from itertools import permutations
from pathlib import Path
import re
import struct
import subprocess
import tempfile

END = (0xF800180F, 0, 0xBF810000)  # export v0 in all channels
ZERO = 0x7E000280


def scalar(dst, bits):
    return (0xBE8003FF | dst << 16, bits)


def vector(dst, bits):
    return (0x7E0002FF | dst << 17, bits)


def vop3(op, dst, x, y, z=0):
    return (0xD4000000 | op << 16 | dst, x | y << 9 | z << 18)


def write(lane, src=4):
    return vop3(0x361, 8, src, 128 + lane)


def read(lane, dst=6):
    return vop3(0x360, dst, 264, 128 + lane)


# Save entry EXEC in s4:5, then snapshot live WQM EXEC in s10:11
# between stores. The load evicts s4:5, forcing a real lane reload.
WQM = (0xBE84047E, 0xBEFE0A7E)
HIGH = write(19, 5)
LOW = write(2, 4)
COPY = 0xBE8A047E
RESTORE_COPY = 0xBEFE040A
EVICT = (0xF4280100, 0xFA000010)
WAIT = 0xBF8C007F
SPILLED = (*WQM, *HIGH, COPY, *LOW, *EVICT)
RELOAD = (*read(19, 13), *read(2, 12))


def positive():
    # Name, generated body, exact exported bits. Use the old destination
    # as an operand so a write cannot discard the reaching definition.
    for name, op, a, b, expected in [
        ("add-wrap", 2, 0xffffffff, 1, 0),
        ("add-sign", 2, 0x7fffffff, 1, 0x80000000),
        ("sub", 3, 0, 1, 0xffffffff),
        ("mul", 0x26, 0x80000001, 2, 2),
        ("and", 0xe, 0xff00ffff, 0x12345678, 0x12005678),
        ("lshr", 0x20, 0x80000001, 63, 1),
        ("lshl", 0x1e, 3, 33, 6),
    ]:
        word = 0x80000000 | op << 23 | 4 << 16 | 5 << 8 | 4
        yield name, (*scalar(4, a), *scalar(5, b), word, 0x7E000204), expected
    yield "addk", (*scalar(4, 1), 0xB784FFFF, 0x7E000204), 0
    yield "high-copy", (*scalar(105, 0x80000000), 0xBEE60369, 0x7E000266), 0x80000000
    yield "extract", (*vector(1, 0x80000000), *vop3(0x148, 0, 257, 191, 132)), 1
    yield "width-zero", (*vector(1, 0xffffffff), *vop3(0x148, 0, 257, 128, 160)), 0
    yield "shift-add", (*vector(1, 0xffffffff), *vop3(0x346, 0, 257, 161, 131)), 1
    yield "high-product", (*vector(1, 0xffffffff), *vop3(0x16a, 0, 255, 257), 0xffffffff), 0xfffffffe
    yield "ashr", (*vector(1, 0x80000000), 0x300002BF), 0xffffffff
    yield "lshr-sdwa", (*scalar(4, 0x80000000), 0x2C0008F9, 0x868606BF), 1
    yield "sub-sdwa", (*vector(1, 0), *scalar(4, 1), 0x4C0008F9, 0x86060601), 0xffffffff
    yield "mov-dword", (*scalar(4, 0x7fc01234), 0x7E0002F9, 0x00861604), 0x7fc01234
    yield "mov-keep", (*vector(0, 0x12345678), 0x7E0002F9, 0x00031100), 0x12341278
    yield "mov-pad", (*vector(1, 0x12345678), 0x7E0002F9, 0x00040501), 0x56780000
    yield "mov-sext", (*vector(1, 0x80000000), 0x7E0002F9, 0x000B0601), 0xffffff80
    yield "mov-fill", (*vector(1, 0x80), 0x7E0002F9, 0x00060901), 0xffff8000
    yield "spill", (*scalar(4, 42), *write(31), *scalar(4, 9), *write(0),
                    *read(31), *read(0, 7), 0x81860706, 0x7E000206), 33
    # An independent uniform lane in the same VGPR must survive both restores.
    for name, order in [("restore-first", (RESTORE_COPY, *RELOAD)),
                        ("reload-first", (*RELOAD, RESTORE_COPY))]:
        yield f"two-exec-{name}", (*write(7, 157), *SPILLED, WAIT, *order, 0xBEFE040C,
                                  *read(7), 0x7E000206), 29
    # The wait retires a load into the future copy pair. A disjoint load
    # after the snapshot can remain pending until after the low store.
    yield "two-exec-loads", (*WQM, 0xF4280200, 0xFA000010, *HIGH, WAIT, COPY,
                             0xF4280300, 0xFA000010, *LOW, WAIT, RESTORE_COPY,
                             0xBEFE0404, ZERO), 0
    yield "two-exec-wait", (*WQM, *HIGH, COPY, *LOW, *EVICT, WAIT, *read(19, 5),
                            *read(2, 4), RESTORE_COPY, 0xBEFE0404, ZERO), 0
    yield "spill-replace", (*write(3, 129), *write(3, 130), *read(3), 0x7E000206), 2
    for x, expected in [(0, 0), (7, 0x3ee00000), (8, 0xbf000000), (255, 0xbd800000)]:
        yield f"offset-{x}", (*vector(1, x), 0x7E001D01), expected
    for x, expected in [(0, 0), (0x80000000, 0), (0xbf800000, 0), (0x3fc00000, 1),
                        (0x4f7fffff, 0xffffff00), (0x4f800000, 0xffffffff),
                        (0x7f800000, 0xffffffff), (0x7fc01234, 0), (0xffc01234, 0)]:
        yield f"uint-{x}", (*vector(1, x), 0x7E000F01), expected
    yield "uint-abs", (*vector(1, 0xbfc00000), 0x7E000EF9, 0x00260601), 1
    yield "mixed-mul", (*scalar(4, 0x40000000), *vector(1, 0xbfc00000), 0x10000204), 0xc0400000
    # Alias the first input. Halve the entire sum after separate rounding.
    mad, sources = vop3(0x141, 0, 256, 257, 258)
    for x, y, z, expected in [
        (0xbfc00000, 0x40000000, 0x3f000000, 0xbfa00000),  # (-1.5*2+.5)/2
        (0x3f000000, 0x3f000000, 0x3f000000, 0x3ec00000),
        (0x3f800001, 0x3f7ffffe, 0xbf800000, 0),
    ]:
        inputs = (*vector(0, x), *vector(1, y), *vector(2, z))
        yield f"mad-half-{x}", (*inputs, mad, sources | 3 << 27), expected
    med, sources = vop3(0x157, 0, 257, 258, 256)
    for name, x, y, z, expected in [
        ("negative", -2, -1, 1, 0), ("zero", -1, 0, 1, 0),
        ("fraction", 2, .25, -1, .25), ("one", 1, 2, 0, 1),
        ("above", 3, 2, -1, 1), ("nan", float("nan"), .75, .25, .25),
        ("two-nan", float("nan"), 2, float("nan"), 1),
        ("all-nan", float("nan"), float("nan"), float("nan"), 0),
    ]:
        a, b, c, bits = struct.unpack("<4I", struct.pack("<4f", x, y, z, expected))
        inputs = (*vector(1, a), *vector(2, b), *vector(0, c))
        yield f"med-clamp-{name}", (*inputs, med | 0x8000, sources), bits
    yield "med-plain", (*vector(0, 0x40000000), *vop3(0x157, 0, 256, 256, 256)), 0x40000000
    # Inline float, |VGPR|, inline integer bits. The destination aliases v0
    # except in the distinct-source case, where old v0 is deliberately zero.
    for name, left, middle, right, expected in [
        ("negative", 242, 0xbf000000, 128, 0x3f000000),
        ("positive", 242, 0x3f000000, 128, 0x3f000000),
        ("distinct", 244, 0xbfc00000, 128, 0x3fc00000),
        ("tie", 242, 0xbf800000, 128, 0x3f800000),
        ("negative-left", 243, 0xbf000000, 128, 0),
        ("negative-zero", 243, 0x80000000, 129, 0),
        ("positive-zero", 243, 0, 129, 0),
        ("negative-inf", 242, 0xff800000, 128, 0x3f800000),
        ("positive-inf", 242, 0x7f800000, 128, 0x3f800000),
        ("nan", 243, 0xffc00123, 128, 0xbf800000),
    ]:
        reg = 3 if name == "distinct" else 0
        med, sources = vop3(0x157, 0, left, 256 + reg, right)
        yield f"med-abs-{name}", (ZERO, *vector(reg, middle), med | 0x200, sources), expected
    # (1+2^-23)*(1-2^-23)-1 distinguishes two roundings from a fused operation.
    args = (*vector(4, 0x3f800001), *scalar(5, 0x3f7ffffe), *scalar(6, 0xbf800000))
    yield "mixed-mad", (*args, *vop3(0x141, 0, 260, 5, 6)), 0
    yield "mixed-fma", (*args, *vop3(0x14b, 0, 260, 5, 6)), 0xa8800000
    for x, expected in [(0x3fa00000, 0xbf800000), (0xbfa00000, 0x40000000),
                        (0x40000000, 0xc0000000), (0x3f000000, 0x80000000),
                        (0, 0x80000000), (0x80000000, 0), (0x7fc01234, 0xffc01234),
                        (0x7f800000, 0xff800000), (0xff800000, 0x7f800000)]:
        yield f"ceil-neg-{x}", (*vector(1, x), 0x7E0044F9, 0x00160601), expected
    # In-place sqrt, then clamp. Expected binary32 results include +0 for NaN.
    for x, expected in [(0, 0), (0x80000000, 0), (0x3e800000, 0x3f000000),
                        (0x3f000000, 0x3f3504f3), (0x3f800000, 0x3f800000),
                        (0x40800000, 0x3f800000), (0xbf800000, 0),
                        (0x7f800000, 0x3f800000), (0xff800000, 0), (0x7fc01234, 0)]:
        yield f"sqrt-clamp-{x}", (*vector(0, x), 0x7E0066F9, 0x00062600), expected
    yield "sqrt-distinct", (ZERO, *vector(3, 0x3e800000), 0x7E0066F9, 0x00062603), 0x3f000000
    yield "sqrt-plain", (*vector(1, 0x40800000), 0x7E006701), 0x40000000
    yield "fract-neg", (*vector(1, 0x3fa00000), 0x7E0040F9, 0x00160601), 0x3f400000
    yield "fract-limit", (*vector(1, 0xb1000000), 0x7E004101), 0x3f7fffff
    yield "fract-scale", (*vector(1, 0x3f400000), 0x7E0040F9, 0x00066601), 0x3f800000
    yield "rsq-abs", (*vector(1, 0xc0800000), 0x7E005CF9, 0x00260601), 0x3f000000


def negative():
    # Move ABS with its operand. Only the validated source order is supported.
    for order in permutations((242, 256, 128)):
        if order != (242, 256, 128):
            med, sources = vop3(0x157, 0, *order)
            yield f"med-order-{order[0]}-{order[1]}", (ZERO,), (med | 0x100 << order.index(256), sources)
    med, sources = vop3(0x157, 0, 242, 256, 128)
    yield "med-abs-undefined", (), (med | 0x200, sources)
    for flags in (0x100, 0x400, 0x300, 0x600, 0x700, 0x8200):
        yield f"med-flags-{flags}", (ZERO,), (med | flags, sources)
    for mod in (1, 2, 3, 4, 8, 16):
        yield f"med-abs-mod-{mod}", (ZERO,), (med | 0x200, sources | mod << 27)
    # Prefix is known-good. Require rejection at the tested instruction,
    # even if the later wait or full overwrite would conceal the error.
    load = EVICT
    sample = (0x7E0002F2, 0x7E0202F2, 0xF09C0108, 0x00400800)
    saved = WQM
    yield "undefined-mul", (), (0x10000804,)
    yield "undefined-mad", (), vop3(0x141, 0, 260, 5, 6)
    yield "undefined-preserve", (), (0x7E0002F9, 0x00801004)
    yield "pending-scalar", load, (0x81058104,)
    yield "pending-mul", load, (0x10000404,)
    yield "pending-write", load, (0x81048181,)
    yield "pending-lane", load, write(0)
    yield "pending-mad", sample, vop3(0x141, 0, 264, 5, 6)
    yield "pending-vgpr", sample, (0x30001081,)
    yield "pending-lane-dst", sample, write(0)
    yield "pending-preserve", sample, (0x7E1002F9, 0x00801004)
    for name, gap in [
        ("alias", (0xBE84047E,)), ("overlap", (0xBE85047E,)),
        ("scalar-source", (0xBE8A0404,)), ("exec-write", (0xBEFE0404,)),
        ("duplicate", (COPY, 0xBE8C047E)), ("vector", (COPY, *vector(8, 0))),
        ("saved-write", (COPY, *scalar(5, 0))), ("copy-write", (COPY, *scalar(10, 0))),
        ("restore", (COPY, RESTORE_COPY)), ("load-alias", (COPY, 0xF4280200, 0xFA000010)),
    ]:
        yield f"two-exec-{name}", WQM, (*HIGH, *gap, *LOW)
    yield "two-exec-missing", WQM, (*HIGH, COPY)
    yield "two-exec-same-lane", WQM, (*HIGH, COPY, *write(19, 4))
    yield "two-exec-pending-copy", (*WQM, 0xF4280200, 0xFA000010, *HIGH), (COPY, *LOW)
    yield "two-exec-opaque", SPILLED, write(6, 10)
    yield "two-exec-missing-copy-restore", SPILLED, (0xBEFE0404,)
    yield "two-exec-clobber", SPILLED, scalar(11, 0)
    yield "two-exec-reuse", SPILLED, write(2, 129)
    yield "two-exec-stale", (*SPILLED, *vector(8, 0)), read(19, 13)
    yield "two-exec-pending", (*SPILLED, 0xBF8C3F70), read(19, 5)
    yield "two-exec-copy-dst", SPILLED, read(19, 11)
    yield "two-exec-low-first", SPILLED, read(2, 12)
    yield "two-exec-wrong-pair", (*SPILLED, *read(19, 13)), read(2, 14)
    yield "two-exec-partial", (*SPILLED, *read(19, 13)), (RESTORE_COPY,)
    yield "two-exec-wrong-order", (*SPILLED, *RELOAD), (0xBEFE040C,)
    yield "two-exec-wrong-outer", (*SPILLED, *RELOAD, RESTORE_COPY), (0xBEFE0404,)
    yield "saved-read", saved, write(0, 5)
    yield "saved-write", saved, (0x81058181,)
    yield "saved-restore", (*saved, *write(0, 130)), read(0, 4)
    yield "unwritten-lane", write(1), read(0)
    yield "wave-dependent", (), write(32)
    yield "dynamic-lane", (), vop3(0x361, 8, 4, 5)
    yield "varying-spill", (ZERO,), write(0, 256)
    yield "whole-vgpr", write(1), (0x7E000308,)
    yield "stale-lane", (*write(1), *vector(8, 0)), read(1)
    yield "stale-mask", (ZERO, 0x7C0600F0, 0x816B8181), (0x02020080,)
    yield "scc", (0x81048181,), (0xBE8503FD,)
    for name, op, flags, mods in [
        ("mad-double", 0x141, 0, 1), ("mad-quad", 0x141, 0, 2),
        ("mad-half-clamp", 0x141, 0x8000, 3), ("mad-half-neg", 0x141, 0, 7),
        ("mad-half-abs", 0x141, 0x100, 3), ("fma-half", 0x14b, 0, 3),
        ("med-scale", 0x157, 0x8000, 3), ("med-neg", 0x157, 0x8000, 4),
        ("med-abs", 0x157, 0x8100, 0),
    ]:
        word, sources = vop3(op, 0, 256, 256, 256)
        yield name, (ZERO,), (word | flags, sources | mods << 27)
    yield "mov-clamp", (ZERO,), (0x7E0002F9, 0x00062600)
    yield "mov-scale", (ZERO,), (0x7E0002F9, 0x00064600)
    yield "mov-reserved", (ZERO,), (0x7E0002F9, 0x00460600)
    yield "shift-scale", (ZERO,), (0x2C0000F9, 0x06064600)
    yield "sub-neg", (ZERO,), (0x4C0000F9, 0x06160600)
    yield "mulhi-extra", (ZERO,), vop3(0x16a, 0, 256, 129, 130)
    yield "bfe-scale", (ZERO,), vop3(0x148, 0, 256, 129, 130 | 512)
    for name, modifier in [("selector", 0x00170600), ("partial", 0x00160500),
                           ("scale", 0x00164600), ("clamp", 0x00162600),
                           ("preserve", 0x00161600), ("abs", 0x00360600),
                           ("plain", 0x00060600), ("reserved", 0x01160600)]:
        yield f"ceil-{name}", (ZERO,), (0x7E0044F9, modifier)
    yield "ceil-undefined", (), (0x7E0044F9, 0x00160608)
    for name, modifier in [
        ("unclamped", 0x00060600), ("double", 0x00066600), ("quad", 0x0006a600),
        ("half", 0x0006e600), ("partial", 0x00062500), ("preserve", 0x00063600),
        ("subword", 0x00052600), ("sext", 0x000e2600), ("neg", 0x00162600),
        ("abs", 0x00262600), ("reserved", 0x00462600), ("upper", 0x01062600),
    ]:
        yield f"sqrt-{name}", (ZERO,), (0x7E0066F9, modifier)
    yield "sqrt-scalar", scalar(4, 0), (0x7E0066F9, 0x00862604)
    yield "sqrt-undefined", (), (0x7E0066F9, 0x00062608)
    yield "sqrt-pending", sample, (0x7E0066F9, 0x00062608)
    yield "fract-reserved", (ZERO,), (0x7E0040F9, 0x01060600)
    yield "uint-clamp", (ZERO,), (0x7E000EF9, 0x00062600)
    yield "after-export", (ZERO, *END[:2]), (0x7E000F00,)


def assertions(stages, path):
    """Write compile-time checks for the generated fixtures only."""
    # Constant-fold the actual emitted scalar expressions as C++23. The math
    # references cover these fixture inputs only. The fused test product and
    # sum are both exact in double. No claim about Metal device rounding.
    header = """#include <bit>
namespace pixel_alu_fixture {
using uint = unsigned;
template<class T, class U> constexpr T as_type(U x) { return std::bit_cast<T>(x); }
constexpr uint mulhi(uint x, uint y) { return (1ull * x * y) >> 32; }
constexpr float abs(float x) { return x < 0 ? -x : x; }
constexpr float fma(float x, float y, float z) { return float(double(x) * y + z); }
constexpr bool isfinite(float x) { return (as_type<uint>(x) & 0x7f800000u) != 0x7f800000u; }
constexpr float ceil(float x) {
    if (!isfinite(x) || x == 0) return x;
    if (x < 0 && x > -1) return -0.0f;
    return int(x) + float(x > int(x));
}
constexpr float floor(float x) { return int(x) - float(x < int(x)); }
constexpr float fmin(float x, float y) { return x < y ? x : y; }
constexpr float saturate(float x) { return x > 0 ? fmin(x, 1) : 0; }
constexpr double root_of(float x) {
    if (x < 0) return as_type<float>(0x7fc00000u);
    if (!isfinite(x) || x == 0) return x;
    double root = 1;
    for (int n = 0; n < 12; ++n) root = (root + x / root) * 0.5;
    return root;
}
constexpr float sqrt(float x) { return float(root_of(x)); }
constexpr float rsqrt(float x) { return float(1 / root_of(x)); }
"""
    # Check the emitted median helper itself, including its NaN handling.
    helper = re.search(r"inline uint med3_key.*?inline uint med3_bits.*?\n}", stages["med-plain"], re.S)
    if not helper:
        raise AssertionError("missing median helper")
    header += helper[0].replace("inline uint", "constexpr uint") + "\n"
    for name, _, bits in positive():
        stage = stages[name]
        body = re.search(r"    ArchivePixelOut out;\n(.*?)    out\.color0 = as_type<float4>\(uint4\((r\d+),", stage, re.S)
        if name.startswith("sqrt-clamp-") and "saturate(sqrt(" not in stage:
            raise AssertionError(name)
        if not body:
            raise AssertionError(name)
        header += ('static_assert([] {\n' + body[1] +
                   f'    return {body[2]};\n}}() == {bits}u, "{name}");\n')
    with path.open("x") as out:
        out.write(header + "}\n")


def check(probe, output):
    cases = {}
    with tempfile.TemporaryDirectory() as tmp:
        for name, words, _ in positive():
            cases[name] = (words, None)
        for name, prefix, bad in negative():
            cases[name] = ((*prefix, *bad, ZERO), 4 * len(prefix))
        files = []
        for name, (words, _) in cases.items():
            path = Path(tmp) / f"pixel-{name}.bin"
            path.write_bytes(struct.pack(f"<{len(words)+3}I", *words, *END))
            files.append(path)
        result = subprocess.run([probe, "--no-metal", *files], check=True, capture_output=True, text=True)
        if output:
            stages = {name: subprocess.check_output(
                [probe, "--no-metal", "--pixel-inspect", "-", Path(tmp) / f"pixel-{name}.bin"],
                text=True) for name, _, _ in positive()}
    rows = {}
    for line in result.stdout.splitlines():
        row = line.split("\t")
        if row[0] == "R" and row[2] in ("decode", "direct_msl"):
            rows[row[1][6:-4]] = row
    errors = []
    for name, (_, pc) in cases.items():
        row = rows.get(name)
        if (name == "sqrt-subword" and row and row[2:4] == ["decode", "failed"] and
                row[-1] == "VOP1 SDWA source selector 5 of opcode 0x33 at pc 0x4 is not supported"):
            continue
        if name == "ceil-selector" and row and row[2:4] == ["decode", "failed"] and row[-1] == "VOP1 SDWA selector is invalid":
            continue
        if name == "bfe-scale" and row and row[2:4] == ["decode", "failed"] and "VOP3 source modifiers" in row[-1]:
            continue
        if not row or row[2] != "direct_msl" or (row[3:5] != (["ok", ""] if pc is None else ["failed", str(pc)])):
            errors.append(f"{name}: {row}")
    if errors:
        raise AssertionError("\n".join(errors))
    if output:
        assertions(stages, output)
    print(f"{len(cases)} static translation checks passed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", required=True, type=Path)
    parser.add_argument("--assertions", type=Path, help="write compile-time checks for generated pixel expressions")
    args = parser.parse_args()
    check(args.probe, args.assertions)
