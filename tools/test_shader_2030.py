"""Generated primitive ABS comparison checks. Run with --probe PATH_TO_SHADER_PROBE."""
import argparse
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile

from test_shader_1660 import mov, program


GT_ZERO = 0x7C0900F9
VECTOR = 0x86260005  # abs(v5) > 0 into VCC
SCALAR = 0x86A60008  # abs(s8) > 0 into VCC
PAIR = VECTOR | 0x8000  # explicit s0:1


def select(pair):
    # Read the predicate while overwriting the input v5.
    return [0xD5010005, 261 | 264 << 9 | pair << 18]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", required=True, type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        shader = Path(tmp) / "primitive-generated.bin"
        state = Path(tmp) / "state"

        def inspect(body, users=(), reject=None):
            words = program(body)
            shader.write_bytes(struct.pack(f"<{len(words)}I", *words))
            state.write_bytes(struct.pack(f"<Q{len(users)}I", 0, *users))
            out = subprocess.check_output(
                [args.probe, "--no-metal", "--vertex-inspect", state, shader], text=True)
            assert "\tdecode\tok\t" in out, out
            if reject:
                row = next(line for line in out.splitlines() if "\tdirect_msl\t" in line)
                assert "\tfailed\t" in row and reject in row, row
                return
            for phase in ("ir32", "ir64", "direct_msl"):
                assert f"\t{phase}\tok\t" in out, out
            return out

        # Execute the emitted helper and actual lane selects as host C++.
        # The independent oracle uses IEEE float arithmetic on the original bits.
        values = (0, 0x80000000, 1, 0x80000001, 0xBF800000, 0x40000000,
                  0x7F800000, 0xFF800000, 0x7FC12345, 0xFF812345)
        cases = []
        for mod, dst in ((VECTOR, 106), (PAIR, 0), (SCALAR, 106)):
            for bits in values:
                overwrite = [mov(8, 128)] if mod == SCALAR else []
                out = inspect([GT_ZERO, mod, *overwrite, *select(dst)], (bits,))
                expr = re.search(r"uint r0 = (.*?);", out)
                assert expr and "rdna_compare" in expr[1], out
                lane = 7 if mod == SCALAR else bits
                cases.append(f"""{{ uint id = {lane}u, inst = 42u;
                    bool expected = std::fabs(std::bit_cast<float>({bits}u)) > 0.0f;
                    if (({expr[1]}) != (expected ? inst : id)) return 1;
                }}""")
        helper = re.search(r"inline uint rdna_order.*?inline bool rdna_compare.*?\n}", out, re.S)
        assert helper
        code = ["#include <bit>", "#include <cmath>", "using uint = unsigned;",
                helper[0], "int main() {", *cases, "}"]
        exe = Path(tmp) / "compare"
        compiler = ["xcrun", "--sdk", "macosx", "c++"] if sys.platform == "darwin" else ["c++"]
        subprocess.run([*compiler, "-std=c++20", "-x", "c++", "-", "-o", exe],
                       input="\n".join(code), text=True, check=True)
        subprocess.run([exe], check=True)

        # Reject reserved fields, partial selects, sign extension, NEG and ABS1.
        for bit in (8, 17, 19, 20, 22, 25, 27, 28, 29, 30, 31):
            inspect([GT_ZERO, VECTOR ^ (1 << bit)], reject="VCmpGtF32")
        for mod in (VECTOR + 1, SCALAR, PAIR | 0x100):
            inspect([GT_ZERO, mod], reject="VCmpGtF32")
        inspect([GT_ZERO, SCALAR | 0x8000], (1,), reject="VCmpGtF32")
        inspect([GT_ZERO, PAIR, *select(106)], reject="VCndmaskB32")
        inspect([GT_ZERO | 1 << 9, VECTOR], reject="VCmpGtF32")
        inspect([GT_ZERO, VECTOR, 0xBF870001, 0x7E0A0308], reject="SCbranchVccnz")
        for mod, dst in ((VECTOR, 106), (PAIR, 0)):
            for half in (dst, dst + 1):
                inspect([GT_ZERO, mod, mov(half, 128), *select(dst)], reject="VCndmaskB32")


if __name__ == "__main__":
    main()
