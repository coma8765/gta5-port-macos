"""Generated vertex source checks. Run with --probe PATH_TO_SHADER_PROBE."""
import argparse
from itertools import permutations
import math
import re
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from test_shader_1660 import LOAD_WAIT, PARAM, POSITION, bfe, mov, program, sop


def check_reciprocal(inspect):
    op, flags = 0x7E0A54F9, 0x00260600
    out = inspect([op, flags | 5, 0x7E100305])  # v5 = rcp(abs(v5)), then copy to v8
    expr = re.search(r"uint r0 = (.*?);", out)
    assert expr and expr[1] == "as_type<uint>(1.0f / abs(as_type<float>(id)))"
    assert "uint r1 = r0;" in out

    # Execute the emitted expression as host C++ against fixed IEEE-754 results.
    code = """
#include <bit>
#include <cmath>
using uint = unsigned;
using std::abs;
template<class T, class U> T as_type(U x) { return std::bit_cast<T>(x); }
uint reciprocal(uint id) { return """ + expr[1] + """; }
int main() {
    return !(reciprocal(0x3e800000u) == 0x40800000u &&
             reciprocal(0xbf000000u) == 0x40000000u &&
             reciprocal(0u) == 0x7f800000u && reciprocal(0x80000000u) == 0x7f800000u &&
             reciprocal(0x7f800000u) == 0u && reciprocal(0xff800000u) == 0u &&
             std::isnan(as_type<float>(reciprocal(0xffc12345u))));
}
"""
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "reciprocal"
        compiler = ["xcrun", "--sdk", "macosx", "c++"] if sys.platform == "darwin" else ["c++"]
        subprocess.run([*compiler, "-std=c++20", "-x", "c++", "-", "-o", exe],
                       input=code, text=True, check=True)
        subprocess.run([exe], check=True)

    assert "abs(as_type<float>(inst))" in inspect([op, flags | 8])
    inspect([op, flags | 30], reject="VRcpF32")
    # Partial destination, output scaling, negate, missing ABS, reserved bits, SGPR.
    for bit in (9, 14, 20, 21, 22, 23, 24):
        inspect([op, (flags ^ (1 << bit)) | 8], users=(1,), reject="VRcpF32")


def check_vcc_forward(inspect):
    compare = [0x7C1A10F9, 0x86860080]  # 0 != s8
    zero, jump = 0xBF860000, 0xBF820000
    first = [0x7E0A0308, 0x7E140281]  # v5 = inst, v10 = 1
    other = [0x7E100305, 0x7E140282]  # v8 = incoming id, v10 = 2
    exports = [POSITION[0], 0x050A0805]
    body = [zero | 3, *first, jump | 2, *other]
    # Evaluate the actual joined export on the host. v10 has no live-in,
    # v5 and v8 each retain their incoming value on one edge.
    code = "using uint = unsigned;\n"
    for bits, expected in ((0, (7, 7, 2, 7)), (0x3F800000, (13, 13, 1, 13))):
        out = inspect(compare + body, users=(bits,), exports=exports)
        if not bits:
            helper = re.search(r"inline uint rdna_order.*?inline bool rdna_compare.*?\n}", out, re.S)
            code += helper[0].replace("inline ", "constexpr ") + "\n"
        values = re.findall(r"as_type<float>\((r\d+)\)", out)
        assert len(values) == 4
        code += "static_assert([] { uint id = 7, inst = 13;\n"
        code += "\n".join(re.findall(r"uint r\d+ = .*?;", out))
        code += "return " + " && ".join(f"{v} == {n}u" for v, n in zip(values, expected)) + "; }());\n"
    subprocess.run(["c++", "-std=c++20", "-x", "c++", "-fsyntax-only", "-"],
                   input=code, text=True, check=True)

    def check(arm, **kwargs):
        return inspect(compare + arm, users=(1,), **kwargs)

    inspect(compare + body, reject="missing vertex user register s8")
    inspect([0x7D840A83] + body, reject="SCbranchVccz")  # id == 3 varies
    check([zero | 3, *first, jump | 1, other[0]], exports=exports, reject="Exp")
    check([zero | 3, *first, jump | 1, 0x7E10030A], reject="VMovB32")  # sibling definition
    check([zero | 3, *first, jump, *other], reject="SCbranchVccz")
    check([zero | 3, *first, jump | 1, *compare], reject="SCbranchVccz")  # middle of compare
    check([zero | 3, *first, jump | 2, zero | 2, *other], reject="SCbranchVccz")
    check([zero | 3, *first, jump | 4, zero | 2, first[0], jump | 2, *other], reject="SCbranchVccz")
    check([zero | 3, *first, jump | 4, zero | 2, first[0], jump | 1, other[0]])
    check([zero | 3, *first, jump | 2, 0xF40C0304, 0xFA000000], reject="SLoadDwordx8")
    # The alternate sees the original VCC, but the join cannot publish a
    # predicate overwritten only on the fallthrough.
    select = [0xD5010005, 261 | 264 << 9 | 106 << 18]
    local = [zero | 2, 0x7D840A83, jump | 2, *select]
    assert "(rdna_compare(0u, 1u, 13u)) ? inst : id;" in check(local)
    check(local + select, reject="VCndmaskB32")
    check([0xBF870003, *first, jump | 2, *other], reject="SBranch")
    # A nested EXEC region cannot authorize the outer jump.
    check([zero | 5, 0xBE98247E, 0xBF880001, first[0], 0xBEFE0418, jump | 2, *other],
          reject="SBranch")
    # Each side must retire its own VMEM. The sibling cannot supply a wait.
    load = [0xE0042000, 0x80050505]
    wait = 0xBF8C3F70
    check([zero | 4, *load, wait, jump | 3, *load, wait])
    check([zero | 3, *load, jump | 3, *load, wait], reject="SBranch")
    check([zero | 4, *load, wait, jump | 2, *load], reject="Exp")
    # A pre-branch read reaches the export only if both arms retire it.
    check(load + [zero | 2, wait, jump | 1, wait])
    check(load + [zero | 2, wait, jump | 1, other[1]], reject="Exp")
    check(load + [zero | 2, other[1], jump | 1, wait], reject="Exp")


def check_absolute_less(inspect):
    compare = [0x7C02D4F9, 0x86260005]  # VCC = abs(v5) < old VCC_LO
    select = [0xD5010005, 261 | 264 << 9 | 106 << 18]
    values = (0, 0x80000000, 0x3F800000, 0xBF800000, 0x40000000,
              0x7F800000, 0xFF800000, 0x7FC12345, 0xFFC12345)

    def fp(bits):
        return struct.unpack("<f", struct.pack("<I", bits))[0]

    code = ""
    for rhs in values:
        out = inspect([mov(107, 129), mov(106, 255), rhs] + compare + select)
        if not code:
            helper = re.search(r"inline uint rdna_order.*?inline bool rdna_compare.*?\n}", out, re.S)
            code = "using uint = unsigned;\n" + helper[0].replace("inline ", "constexpr ")
        expr = re.search(r"uint r0 = (.*?);", out)[1]
        assert expr == f"(rdna_compare((id & 0x7fffffffu), {rhs}u, 1u)) ? inst : id"
        code += f"\nconstexpr uint pick{rhs}(uint id, uint inst) {{ return {expr}; }}"
        for lhs in values:
            expected = 42 if abs(fp(lhs)) < fp(rhs) else lhs
            code += f"\nstatic_assert(pick{rhs}({lhs}u, 42u) == {expected}u);"
    subprocess.run(["c++", "-std=c++20", "-x", "c++", "-fsyntax-only", "-"],
                   input=code, text=True, check=True)


def check_neq(inspect):
    op, flags = 0x7C1A00F9, 0x86860000
    compare = [op | 8 << 9, flags | 128]  # inline zero != s8, implicit VCC
    select = [0xD5010005, 261 | 264 << 9 | 106 << 18]
    values = (0, 0x80000000, 0xBF800000, 0x3F800000, 0x7F800000, 0xFF800000, 0x7FC12345)
    for bits in values:
        # Changing s8 after comparison must not change the predicate. Select aliases v5.
        out = inspect(compare + [mov(8, 129)] + select, users=(bits,))
        assert f"(rdna_compare(0u, {bits}u, 13u)) ? inst : id;" in out

    # Check the emitted bitwise implementation against Python float inequality.
    helper = re.search(r"inline uint rdna_order.*?inline bool rdna_compare.*?\n}", out, re.S)
    assert helper
    code = "using uint = unsigned;\n" + helper[0].replace("inline ", "constexpr ")

    def fp(bits):
        return struct.unpack("<f", struct.pack("<I", bits))[0]

    for a in values:
        for b in values:
            expected = "true" if fp(a) != fp(b) else "false"
            code += f"\nstatic_assert(rdna_compare({a}u, {b}u, 13u) == {expected});"
    subprocess.run(["c++", "-std=c++20", "-x", "c++", "-fsyntax-only", "-"],
                   input=code, text=True, check=True)

    branch = [0xBF860001, 0x7E0A0280]
    out = inspect(compare + branch, users=(1,))
    assert "rdna_compare(0u, 1u, 13u)" in out
    replacement = [op | 9 << 9, flags | 129]
    out = inspect(compare + replacement + select, users=(2, 3))
    assert "(rdna_compare(1u, 3u, 13u)) ? inst : id;" in out
    inspect(compare + [0x7D840A83] + branch, users=(1,), reject="SCbranchVccz")
    for n in (106, 107):
        inspect(compare + [mov(n, 128)] + select, users=(1,), reject="VCndmaskB32")
    inspect(compare, reject="missing vertex user register s8")
    # Reject non-integer-inline sources, alternate destinations, partial selectors,
    # extra modifiers and vector inputs even when the register is available.
    invalid = [flags | 8, flags | 240]
    invalid.extend(compare[1] ^ (1 << bit) for bit in (8, 15, 17, 21, 23, 25, 28, 31))
    for mod in invalid:
        inspect([compare[0], mod], users=(1,), reject="VCmpNeqF32")


def check_median(inspect):
    med = 0xD5570005  # Overwrite the source v5.
    def sources(a, b, c):
        return a | b << 9 | c << 18

    for order in permutations((255, 8, 261)):
        out = inspect([med, sources(*order), 0x40000000], users=(0xBF800000,))
        names = {255: "1073741824u", 8: "3212836864u", 261: "id"}
        assert "r0 = med3_bits(" + ", ".join(names[x] for x in order) + ");" in out

    # Compile only the emitted integer helper as host C++ with fixed oracles.
    helper = re.search(r"inline uint med3_key.*?inline uint med3_bits.*?\n}", out, re.S)
    assert helper
    code = "using uint = unsigned;\n" + helper[0].replace("inline uint", "constexpr uint")
    neg, one, inf, nan = 0xBF800000, 0x3F800000, 0x7F800000, 0x7FC00001
    for triple, expected in [
        ((neg, 0, one), 0), ((neg, neg, one), neg),
        ((neg, 0x80000000, 0), 0x80000000), ((0, 0x80000000, one), 0),
        ((0xFF800000, one, inf), one), ((nan, neg, one), neg),
        ((nan, nan, inf), inf), ((nan, nan, nan), nan),
    ]:
        for a, b, c in set(permutations(triple)):
            code += f"\nstatic_assert(med3_bits({a}u, {b}u, {c}u) == {expected}u);"
    subprocess.run(["c++", "-std=c++20", "-x", "c++", "-fsyntax-only", "-"],
                   input=code, text=True, check=True)

    src = sources(255, 8, 261)
    inspect([med, src, 0], reject="missing vertex user register s8")
    for op, args in [(med | 0x100, src), (med | 0x8000, src),
                     (med, src | 1 << 27), (med, src | 1 << 29),
                     (med, sources(255, 8, 262)), (med, sources(255, 261, 264))]:
        inspect([op, args, 0], users=(0,), reject="VMed3F32")


def check_multiply(inspect):
    # s8 * abs(v5) -> v5. Check the emitted expression on the host.
    mul, flags = 0x100A0AF9, 0x26860608
    code = """
#include <bit>
#include <cmath>
using uint = unsigned;
using std::abs;
template<class T, class U> T as_type(U x) { return std::bit_cast<T>(x); }
float saturate(float x) { return std::fmin(1.0f, std::fmax(0.0f, x)); }
int main() {
"""
    neg_zero, inf, nan = 0x80000000, 0x7F800000, 0x7FC00001
    for control, scalar, vector, expected in [
        (flags, 0xC0000000, 0xBFC00000, 0xC0400000), (flags, 0x40000000, 0x3FC00000, 0x40400000),
        (flags, 0x40000000, neg_zero, 0), (flags, neg_zero, 0xBF800000, neg_zero),
        (flags, 0xC0000000, 0xFF800000, 0xFF800000), (flags, inf, 0xBF800000, inf),
        (flags, nan, 0x3F800000, None), (flags, 0x40000000, nan, None), (flags, 0, inf, None),
        (0x06A60608, 0xC0000000, 0xBF000000, 0xBF800000),
        (0x06A60608, neg_zero, 0xBF800000, neg_zero),
        (flags | (1 << 13), 0xBF800000, 0xBF000000, 0),
        (flags | (1 << 13), 0x40000000, 0xBE800000, 0x3F000000),
        (0x2686066A, 0xC0000000, 0xBF800000, 0xC0000000),
        (0x2686066A, 0x3F800000, neg_zero, 0),
        (0x2686066A, nan, 0xBF800000, None),
        (0x2686266A, 0x40000000, 0xBF800000, 0x3F800000),
        (0x2686266A, nan, 0xBF800000, 0),
        (0x2686266B, 0x40000000, 0xBE800000, 0x3F000000),
        (0x2686266B, 0xBF800000, 0xBF000000, 0),
        (0x2686266B, 0x40000000, 0xBF800000, 0x3F800000),
        (0x2686266B, nan, 0xBF800000, 0),
    ]:
        if (control & 255) == 107:
            out = inspect([mov(107, 255), scalar, mov(106, 128), mul, control, 0x7E100305])
            assert "uint r1 = r0;" in out
        elif (control & 255) == 106:
            out = inspect([0xBEEA03FF, scalar, mul, control])
        else:
            out = inspect([mul, control], users=(scalar,))
        expr = re.search(r"uint r0 = (.*?);", out)[1]
        x = f"as_type<float>({scalar}u)"
        product = (f"abs({x}) * as_type<float>(id)" if control == 0x06A60608
                   else f"{x} * abs(as_type<float>(id))")
        if control & (1 << 13):
            product = f"saturate({product})"
        assert expr == f"as_type<uint>({product})"
        check = "std::isnan(as_type<float>(r))" if expected is None else f"r == {expected}u"
        code += f"{{ uint id = {vector}u, r = {expr}; if (!({check})) return 1; }}\n"
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "multiply"
        sdk = []
        if sys.platform == "darwin":
            path = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True)
            sdk = ["-isysroot", path.strip()]
        subprocess.run(["c++", *sdk, "-std=c++20", "-x", "c++", "-", "-o", exe],
                       input=code + "}", text=True, check=True)
        subprocess.run([exe], check=True)

    inspect([mul, flags], reject="missing vertex user register s8")
    inspect([0x100A0CF9, flags], users=(0,), reject="VMulF32")  # undefined v6
    # Partial writes, unused policy, scaling, subwords, extension,
    # extra signs/ABS, reserved bits and scalar second operand. Clearing
    # bit 23 selects v8 instead of s8, covered by check_vector_sdwa.
    for bit in (9, 11, 14, 15, 17, 19, 20, 21, 22, 25, 27, 28, 30, 31):
        inspect([mul, flags ^ (1 << bit)], users=(0,), reject="VMulF32")


def check_vector_sdwa(inspect):
    # v8 (inst) and v5 (id). Overwrite either input and read the new value.
    values = (0, 0x80000000, 0xC0000000, 0x3FC00000, 0x7F800000, 0xFF800000, 0xFFC12345)

    def fp(bits):
        return struct.unpack("<f", struct.pack("<I", bits))[0]

    code = """
#include <bit>
#include <cmath>
using uint = unsigned;
using std::abs;
template<class T, class U> T as_type(U x) { return std::bit_cast<T>(x); }
int main() {
"""
    for name, op, flags, formula, reference in (
        ("VAddF32", 0x06000AF9, 0x16160608, "-as_type<float>(inst) + -as_type<float>(id)",
         lambda a, b: fp(a ^ 0x80000000) + fp(b ^ 0x80000000)),
        ("VMulF32", 0x10000AF9, 0x26060608, "as_type<float>(inst) * abs(as_type<float>(id))",
         lambda a, b: fp(a) * fp(b & 0x7FFFFFFF)),
    ):
        word = op | 5 << 17
        out = inspect([word, flags, 0x7E0C0305])
        expr = re.search(r"uint r0 = (.*?);", out)[1]
        assert expr == f"as_type<uint>({formula})" and "uint r1 = r0;" in out
        alias = inspect([op | 8 << 17, flags, 0x7E0C0308])
        assert f"uint r0 = {expr};" in alias and "uint r1 = r0;" in alias

        # Execute the emitted expression against sign-bit operations followed
        # by Python arithmetic. Compare zero signs exactly and NaNs by class.
        for a in values:
            for b in values:
                expected = reference(a, b)
                bits = struct.unpack("<I", struct.pack("<f", expected))[0]
                check = "std::isnan(as_type<float>(r))" if math.isnan(expected) else f"r == {bits}u"
                code += f"{{ uint inst = {a}u, id = {b}u, r = {expr}; if (!({check})) return 1; }}\n"

        # Undefined v6 on either side, or a defined scalar s8 on the right.
        inspect([word, (flags & ~255) | 6], reject=name)
        inspect([(word & ~(255 << 9)) | 6 << 9, flags], reject=name)
        inspect([(word & ~(255 << 9)) | 8 << 9, flags | 1 << 31], users=(1,), reject=name)
        # Reject partial writes, unused policy, scaling, clamp, subwords,
        # extension, reserved bits and unsupported source modifiers.
        for bit in (9, 11, 13, 14, 15, 17, 19, 20, 21, 22, 25, 27, 28, 30, 31):
            inspect([word, flags ^ (1 << bit)], reject=name)
        if name == "VAddF32":
            for bit in (23, 29):
                inspect([word, flags ^ (1 << bit)], users=(1,), reject=name)

    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "vector_sdwa"
        compiler = ["xcrun", "--sdk", "macosx", "c++"] if sys.platform == "darwin" else ["c++"]
        subprocess.run([*compiler, "-std=c++20", "-x", "c++", "-", "-o", exe],
                       input=code + "}", text=True, check=True)
        subprocess.run([exe], check=True)


def check_indexed_xy(inspect):
    # Load a descriptor, offset field and condition from one scalar table.
    table = [0xF40C0304, 0xFA000000, LOAD_WAIT]
    offset = bfe(107, 16, 5, 8)
    compare = [0xBF068011]  # s17 == 0
    choose = [0x850FFF0F, 0x4DFAC]  # s15 = SCC ? s15 : float4
    median = [0xD557000A, 255 | 16 << 9 | 261 << 18, 0x40000000]
    other_load = [0xE00C2000, 0x80050C08]  # independent v12:15 from s20:23
    xy = [0xE0042004, 0x6B030505]  # v5 is the index and first destination
    wait = [0xBF8C3F70]
    exports = [POSITION[0], 0x06050605]
    for work, slot in ((median, 0), (other_load, 1)):
        prefix = table + offset + compare + work
        body = prefix + choose + xy + wait
        out = inspect(body, exports=exports)
        pc = 4 * program(body).index(xy[0])
        assert "(b0[5] == 0u) ? b0[3] : 319404u;" in out
        for lane in range(2):
            assert (f"word{pc}_{lane} = id < shape{slot}.y ? "
                    f"data{slot}[id * shape{slot}.x + {lane+1}u] : 0u;") in out
        assert f"word{pc}_2" not in out
        # An intervening SCC writer invalidates the comparison proof.
        inspect(prefix + [0x87128310] + choose + xy + wait, reject="BufferLoadFormatXy")
        inspect(body[:-1], exports=exports, reject="Exp")

    selected = table + offset + compare + median + choose
    # A newer comparison replaces the old one even across the same vector work.
    replaced = table + offset + compare + [0xBF068010] + median + choose
    out = inspect(replaced + xy + wait, exports=exports)
    assert "(b0[4] == 0u) ? b0[3] : 319404u;" in out
    inspect(table[:2] + offset + compare + median + choose + xy + wait, reject="SBfeU32")
    # Only s23 of the alternate descriptor has a definition.
    inspect(selected + [mov(23, 128), xy[0], 0x6B050505] + wait, reject="BufferLoadFormatXy")
    # A lane predicate or a conditional write invalidates the scalar pair.
    for clobber in ([0x7D840A83], [0xBF840002, mov(106, 255), 4]):
        inspect(selected + clobber + xy + wait, reject="unproven formatted buffer VCC offset")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", required=True, type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        shader = Path(tmp) / "primitive-generated.bin"
        state = Path(tmp) / "state"
        passed = rejected = 0

        def inspect(body, *, base=0, users=(), exports=None, reject=None):
            nonlocal passed, rejected
            words = program(body, exports=exports)
            shader.write_bytes(struct.pack(f"<{len(words)}I", *words))
            state.write_bytes(struct.pack(f"<Q{len(users)}I", base, *users))
            result = subprocess.check_output(
                [args.probe, "--no-metal", "--vertex-inspect", state if base or users else "-", shader],
                text=True)
            assert "\tdecode\tok\t" in result, result
            if reject:
                row = next(line for line in result.splitlines() if "\tdirect_msl\t" in line)
                assert "\tfailed\t" in row and reject in row, row
                rejected += 1
            else:
                for phase in ("ir32", "ir64", "direct_msl"):
                    assert f"\t{phase}\tok\t" in result, result
                assert "\tmetal\tskipped\t" in result, result
                passed += 1
            return result

        check_indexed_xy(inspect)
        check_reciprocal(inspect)
        check_vcc_forward(inspect)
        check_neq(inspect)
        check_absolute_less(inspect)
        check_median(inspect)
        check_multiply(inspect)
        check_vector_sdwa(inspect)
        getpc = 0xBE801F00
        addc = sop(0x82000000, 1, 128, 1)
        select = sop(0x85000000, 2, 129, 128)
        consume = [0x7E0A0200, 0x7E100201]
        address = [getpc, sop(0x80000000, 0, 255, 0), 256, addc, select, *consume]
        # Identical code, low word carries at only the second relocation.
        for base in (0x200001000, 0xFFFFFF00):
            out = inspect(address, base=base)
            next_pc = base + 4 * (program(address).index(getpc) + 1)
            assert f"r0 = 256u + {next_pc & 0xffffffff}u;" in out
            assert f"r1 = 0u + {next_pc >> 32}u;" in out
            assert "r2 = r1 + uint((r0 < 256u));" in out
            assert "r3 = ((r1 < 0u) || (r2 < r1)) ? 1u : 0u;" in out
            assert "r4 = r0;" in out and "r5 = r2;" in out
        inspect(address, reject="missing vertex program base")
        inspect(address, base=1 << 48, reject="invalid vertex program extent")
        inspect(address, base=1, reject="invalid vertex program extent")
        inspect([getpc, addc], base=0x1000, reject="SAddcU32")
        # The computed pair is a value, never a descriptor or a host pointer.
        inspect(address + [0xF4000300, 0xFA000100, LOAD_WAIT], base=0x1000, reject="SLoadDword")
        out = inspect([getpc, mov(0, 130), *consume], base=0x100001000)
        assert "r0 = 2u;" in out and "r1 = 1u;" in out
        inspect([getpc] + [0xBF800000] * 64, base=(1 << 48)-256, reject="invalid vertex program extent")
        for left, opcode in ((True, 0x8F800000), (False, 0x90800000)):
            for n in (0, 1, 31, 32, 33, 63, 64, 65):
                shift = [sop(opcode, 8, 8, 255), n]
                out = inspect(shift + [select, 0x7E0A0208, 0x7E100209], users=(11, 29))
                k = n % 64
                a, b, op, rev = (11, 29, "<<", ">>") if left else (29, 11, ">>", "<<")
                if not k:
                    lo, hi = "11u", "29u"
                elif k < 32:
                    assert f"r0 = ({b}u {op} {k}u) | ({a}u {rev} {32-k}u);" in out
                    assert f"r1 = {a}u {op} {k}u;" in out
                    lo, hi = ("r1", "r0") if left else ("r0", "r1")
                else:
                    assert f"r0 = {a}u {op} {k-32}u;" in out
                    lo, hi = ("0u", "r0") if left else ("r0", "0u")
                assert f"(({lo} | {hi}) != 0u) ? 1u : 0u" in out
                assert f"= {lo};" in out and f"= {hi};" in out
        inspect(shift, reject="missing vertex user register s8")
        inspect(shift, users=(11,), reject="missing vertex user register s9")
        inspect([sop(0x8F800000, 0, 9, 129)], users=(1, 2, 3), reject="SLshlB64")

        for bits in (0, 0x80000000, 0x7F800000, 0xFF800000, 0x7FC12345, 0xBFC00000, 0x40200000):
            x = f"as_type<float>({bits}u)"
            out = inspect([0x7E0A54FF, bits, 0x7E1056FF, bits, 0x7E0C42FF, bits, 0x7E0E0EFF, bits])
            assert out.count(f"as_type<uint>(1.0f / {x})") == 2
            assert f"as_type<uint>(trunc({x}))" in out
            assert f"!({x} > 0.0f) ? 0u : {x} >= 4294967296.0f ? 0xffffffffu : uint({x})" in out
        out = inspect([0x7E0A6705, 0x7E105D05, 0x7E0A4505, 0x100A10F9, 0x06164605,
                       0x7E0A02F9, 0x00160605])
        for term in ("sqrt(", "rsqrt(", "ceil(", "-as_type<float>", "* 2.0f", "^ 0x80000000u"):
            assert term in out
        inspect([0x100A10F9, 0x06068605], reject="VMulF32")
        for op in (0x1F, 0x20, 0x2B, 0x2C):
            out = inspect([op << 25 | 5 << 17 | 8 << 9 | 261] + ([0x3F800000] if op % 2 == 0 else []))
            assert ("fma(" in out) == (op >= 0x2B)
            assert ("float p0 =" in out) == (op < 0x2B)
        out = inspect([0xD5410005, 261 | 264 << 9 | 261 << 18 | 5 << 29])
        assert "-as_type<float>(id) * as_type<float>(inst)" in out and "+ -as_type<float>(id)" in out
        # All three operands are VGPRs. Round the product before adding,
        # then double the result even when the output aliases an input.
        mad = 261 | 264 << 9 | 261 << 18
        out = inspect([0xD5410005, mad | 1 << 27])
        assert "#pragma clang fp contract(off)" in out
        assert "float p0 = as_type<float>(id) * as_type<float>(inst);" in out
        assert "uint r0 = as_type<uint>((p0 + as_type<float>(id)) * 2.0f);" in out
        for mode in (2, 3):
            inspect([0xD5410005, mad | mode << 27], reject="VMadF32")
        inspect([0xD5410005, mad | 1 << 27 | 1 << 29], reject="VMadF32")
        product = [0xD5766A05, 261 | 264 << 9 | 128 << 18]
        out = inspect(product + [0xD5010008, 261 | 262 << 9 | 106 << 18])
        assert "id * inst" in out and "mulhi(id, inst)" in out and "(false) ? r1 : r0" in out
        inspect([product[0], product[1] | 1 << 18], reject="VMadU64U32")

        other = [0xF800023F, POSITION[1]]
        out = inspect([], exports=POSITION + other + PARAM)
        assert "varying 0 15\nvarying 3 15" in out
        assert out.index("attr3 [[user(locn3)]]") < out.index("attr0 [[user(locn0)]]")
        for exports in (PARAM + POSITION, POSITION * 2, POSITION + PARAM * 2,
                        POSITION + [0xF8000204, PARAM[1]], [0xF80008C4, POSITION[1]]):
            inspect([], exports=exports, reject="Exp")
        inspect([], exports=[0xF80000D4, 0x00080000] + POSITION, reject="POS1 consumer for mask 4")
        print(f"{passed} translated, {rejected} rejected")


if __name__ == "__main__":
    main()
