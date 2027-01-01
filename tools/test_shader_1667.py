"""Generated static pixel checks. Set PS5_TEST_SHADER_PROBE to the analyzer executable."""
import math
import os
import re
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

PROBE = os.environ.get("PS5_TEST_SHADER_PROBE")
END = 0xbf810000
MOV = 0x7e0002f2  # v0 = 1.0
MOV1 = 0x7e020280  # v1 = 0
FULL = 0xf800180f
PACKED = FULL | 0x400
RGBA = 14 << 2 | 7 << 8
RG = 11 << 2 | 7 << 8
PACK = {5: 0xd7690000, 6: 0xd7680000, 7: 0xd76a0000, 8: 0xd76b0000}


def state(mode, info=RGBA, shader=15, target=15):
    return {0xa1c5: mode, 0xa08e: target, 0xa08f: shader, 0xa31c: info}


def reference(mode, word):
    if mode == 7:
        return min(word, 65535)
    if mode == 8:
        signed = struct.unpack("<i", struct.pack("<I", word))[0]
        return min(max(signed, -32768), 32767) & 65535
    f = struct.unpack("<f", struct.pack("<I", word))[0]
    if math.isnan(f):
        return 0
    scale, minimum = (32767, -1) if mode == 6 else (65535, 0)
    return round(max(minimum, min(1, f)) * scale) & 65535


class PixelTest(unittest.TestCase):
    def setUp(self):
        if not PROBE:
            self.skipTest("set PS5_TEST_SHADER_PROBE to the analyzer executable")

    def probe(self, code, regs=None, vertex=None, reject=None, phase='direct_msl'):
        with tempfile.TemporaryDirectory() as directory:
            shader = Path(directory) / "pixel-generated.bin"
            shader.write_bytes(struct.pack(f"<{len(code)+1}I", *code, END))
            request = "-"
            if regs is not None:
                request = Path(directory) / "state"
                request.write_text("".join(f"reg {k:x} {v:x}\n" for k, v in regs.items()) +
                                   "".join(f"vertex {k:x} {v:x}\n" for k, v in (vertex or {}).items()))
            result = subprocess.check_output(
                [PROBE, "--no-metal", "--pixel-inspect", request, shader], text=True)
        if phase != "decode":
            self.assertIn("\tdecode\tok\t", result)
        if reject:
            self.assertIn(f"\t{phase}\tfailed\t", result)
            self.assertIn(reject, result)
        else:
            self.assertIn("\tdirect_msl\tok\t", result)
            self.assertIn("\tmetal\tskipped\t", result)
        return result

    def test_packing_boundaries(self):
        floats = [-math.inf, -2, -1, -0.5, -0.0, 0, 0.25, 0.5, 1, 2, math.inf, math.nan]
        fp = [struct.unpack("<I", struct.pack("<f", x))[0] for x in floats]
        integers = [x & 0xffffffff for x in (-2**31, -32769, -32768, -1, 0, 1, 32767,
                                             32768, 65535, 65536, 2**31-1)]
        for mode, op in PACK.items():
            with self.subTest(mode=mode):
                # Each VOP3 has one literal and one inline operand. Alternate
                # their order to catch sign bits leaking into the other lane.
                code, expected = [], []
                inline, bits = (0xf0, 0x3f000000) if mode < 7 else (0x81, 1)
                for i, word in enumerate(fp if mode < 7 else integers):
                    a, b = (inline, 255) if i % 2 else (255, inline)
                    lo, hi = (bits, word) if i % 2 else (word, bits)
                    code += [op, a | b << 9, word]
                    expected.append(reference(mode, lo) | reference(mode, hi) << 16)
                result = self.probe(code + [PACKED, 0])
                self.assertIn(f"inferred {mode}\n", result)
                self.assertEqual([int(n) for n in re.findall(r"uint r\d+ = (\d+)u;", result)], expected)

    def test_register_packing_and_overwrite(self):
        for mode, token, unpack in [(5, "pack_norm(user_data[0], false)", "65535.0f"),
                                    (6, "pack_norm(user_data[0], true)", "32767.0f"),
                                    (7, "min(user_data[0], 65535u)", "uint2(as_type<ushort2>"),
                                    (8, "clamp(as_type<int>(user_data[0]), -32768, 32767)", "int2(as_type<short2>")]:
            code = [PACK[mode], 1 << 9, 0x7e020300, PACKED, 0x101]
            result = self.probe(code)
            self.assertIn(token, result)
            self.assertIn(unpack, result)
            self.assertIn(f"inferred {mode}\n", result)
            self.probe(code[:2] + [MOV, PACKED, 0], reject="missing pixel render state")
            self.probe(code, state(4), reject="packing/format mismatch")
        self.probe([PACK[7], 0x200, PACK[6]+1, 0x200, PACKED, 0x100], reject="packing/format mismatch")

    def test_typed_destinations(self):
        for mode, info, mask, field in [(5, 5 << 2, 3, "float4"),
                                        (6, 12 << 2 | 1 << 8, 15, "float4"),
                                        (7, 12 << 2 | 4 << 8, 15, "uint4"),
                                        (8, 4 << 2 | 5 << 8, 1, "int4")]:
            result = self.probe([PACK[mode], 0x200, PACKED, 0], state(mode, info))
            self.assertIn(f"write_mask {mask}\n", result)
            self.assertIn(f"{field} color0 [[color(0)]]", result)
        self.probe([PACK[7] | 0x8000, 0x200, PACKED, 0], reject="VOP3 source modifiers", phase="decode")

    def test_partial_writes(self):
        # Unused sources name an undefined register. Writes are narrowed by
        # the export, physical format and both CB masks independently.
        code = [MOV, MOV1, 0xf8001803, 0xffff0100]
        self.probe(code, reject="missing pixel render state")
        rg = self.probe(code, state(2, RG))
        self.assertIn("uint4(r0, r4, 0u, 0u)", rg)
        self.assertIn("write_mask 3\n", rg)
        ar = self.probe(code, state(3))
        self.assertIn("uint4(r0, 0u, 0u, r4)", ar)
        self.assertIn("write_mask 9\n", ar)
        # Alternate RG16 stores alpha in the second physical channel.
        ra = self.probe(code, state(3, 5 << 2 | 7 << 8 | 1 << 11, target=8))
        self.assertIn("uint4(r0, 0u, 0u, r4)).xwzw;", ra)
        self.assertIn("write_mask 2\n", ra)
        self.assertIn("write_mask 1\n", self.probe([MOV, 0xf8001801, 0xffffff00], state(1, 4 << 2 | 7 << 8)))
        self.assertIn("write_mask 3\n", self.probe([MOV, FULL, 0], state(9, RG)))
        for mask, src in [(1, 0xff00), (3, 0xff00), (8, 0xff), (12, 0xff), (14, 0)]:
            result = self.probe([MOV, 0xf8001c00 | mask, src], state(4, shader=13, target=11))
            self.assertIn("as_type<half2>(r0)", result)
            writes = int(re.search(r"write_mask (\d+)", result)[1])
            self.assertEqual(writes, mask & 9)
            old = [21, 22, 23, 24]
            merged = [0 if writes & 1 << n else v for n, v in enumerate(old)]
            self.assertEqual(merged, [0 if mask & 1 else 21, 22, 23, 0 if mask & 8 else 24])

    def test_multiple_destinations(self):
        regs = state(0x79, shader=0xf0f, target=0x305)
        regs[0xa31c + 2*15] = 5 << 2 | 4 << 8
        # Export slot 2 first, then redefine the register before slot 0.
        code = [PACK[7], 0x200, 0xf800141f, 0, MOV, 0xf800080f, 0]
        result = self.probe(code, regs)
        self.assertIn("uint4 color2 [[color(2)]]", result)
        self.assertIn("float4 color0 [[color(0)]]", result)
        self.assertIn("write_mask 773\n", result)  # 0x305
        self.assertLess(result.index("out.color2 ="), result.index("uint r16 ="))
        self.probe(code, state(0x79), reject="invalid pixel export routing")
        self.probe(code, {**regs, 0xa1c5: 0x49}, reject="packing/format mismatch")

    def test_prior_full_exports(self):
        plain = self.probe([MOV, FULL, 0])
        self.assertIn("inferred 9", plain)
        self.assertIn("uint4(r0, r0, r0, r0)", plain)
        half = self.probe([MOV, 0x5e020100, PACKED, 0x101])
        self.assertIn("inferred 4", half)
        self.assertIn("as_type<half2>(r4)", half)

    def test_packed_pair_and_zero_fill(self):
        # One reaching PKRTZ identifies the format for both enabled pairs.
        half_zero = [MOV, 0x5e000100, MOV1, PACKED]
        for regs in [0x100, 0x001]:
            self.assertIn("inferred 4", self.probe(half_zero + [regs]))
        self.probe(half_zero + [0x100], state(5), reject="packing/format mismatch")
        self.probe([MOV1, PACKED, 0x101], reject="missing pixel render state")
        self.probe([MOV1, PACKED, 0x101], state(4))
        self.probe(half_zero[:-1] + [MOV1 + 1, PACKED, 0x100], reject="missing pixel render state")

    def test_flags_and_missing_state(self):
        for exp, why in [(0xf800080f, "flags"), (0xf800100f, "missing final"),
                         (0xf800188f, "target"), (0xf8001800, "mask")]:
            self.probe([MOV, exp, 0], reject=why)
        for first, second in [(FULL, 0xf800081f), (0xf800100f, FULL), (0xf800100f, 0xf800080f)]:
            self.probe([MOV, first, 0, second, 0], reject="pixel")
        for missing in state(9):
            regs = state(9)
            del regs[missing]
            self.probe([MOV, FULL, 0], regs, reject="missing pixel")
        self.probe([MOV, PACKED, 0], reject="missing pixel render state")
        self.probe([MOV, FULL, 0], state(0x99, shader=255, target=255), reject="missing enabled")
        self.probe([MOV, FULL, 0], state(0), reject="missing pixel export format")
        self.probe([MOV, FULL, 0], state(4), reject="uncompressed format")
        self.probe([MOV, FULL, 0], state(9, RGBA | 0x800), reject="destination format")
        self.probe([MOV, FULL, 0], state(9, 12 << 2 | 4 << 8), reject="destination format")

    def test_mixed_interpolation(self):
        # attr0.x flat from location 3, attr1.y interpolated from location 0.
        code = [0xbefc0300, 0xc8120002, 0xc8140500, 0xc8150501, FULL, 0x04050405]
        regs = {**state(9), 0xa1b3: 2, 0xa1b4: 2, 0xa1b6: 2, 0xa191: 1027, 0xa192: 0}
        vertex = {0: 2, 3: 1}
        result = self.probe(code, regs, vertex)
        self.assertIn("attr0 [[user(locn3), flat]]", result)
        self.assertIn("attr1 [[user(locn0), center_perspective]]", result)
        linear = self.probe(code, {**regs, 0xa1b3: 32, 0xa1b4: 32}, vertex)
        self.assertIn("center_no_perspective", linear)
        self.probe(code, regs, {0: 1, 3: 1}, "unmatched_varying")
        self.probe(code, {**regs, 0xa191: 3}, vertex, "unmatched_varying")
        self.probe(code, {**regs, 0xa1b4: 32}, vertex, "unsupported_pixel_inputs")
        self.probe(code[:3] + [0xc8150101] + code[4:], reject="interpolation route")
        self.probe(code[:3] + [0xc8150601] + code[4:], reject="unsupported pixel")


if __name__ == "__main__":
    if len(sys.argv) > 1:
        PROBE = Path(sys.argv[1]).resolve()
    if not PROBE:
        sys.exit("pass the path to shader_probe")
    result = unittest.TestResult()
    unittest.defaultTestLoader.loadTestsFromTestCase(PixelTest).run(result)
    for test, error in result.errors + result.failures:
        print(test, error, file=sys.stderr)
    print(f"{result.testsRun} static checks, {len(result.failures)} failures, "
          f"{len(result.errors)} errors, {len(result.skipped)} skipped")
    sys.exit(not result.wasSuccessful())
