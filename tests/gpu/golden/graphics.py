"""Controlled offscreen draws. Only the two program allocations come from AW."""
from dataclasses import dataclass, replace
import struct
import zlib

from shader_analysis.pixel_draws import golden_draw

PRIMITIVE = "1717ddd01785464a0e77b6735bfa1d07a5e27a2bac7a6acaa97c83fd93b21a86"
UNVERIFIED_POS1 = "8886b9a135c2bc49ddee624da997e07a5994504643dcb9b7e542447336f3ae4e"
CONSTANT = "b29a8180aa44a90642876c38b7ec0109596584983e08539e74179390261f78a3"


@dataclass(frozen=True)
class DrawCase:
    fixture: str
    primitive: str
    pixel: str
    word: int
    wave: int
    data: bytes
    expected: bytes
    entries: tuple[int, int]
    stage: str = "pixel"

    def run(self, probe, metal):
        return golden_draw(probe, self.data, self.word, self.wave, self.primitive, self.pixel, self.entries, metal=metal)

    def check(self, actual):
        if len(self.expected) != 16 or len(actual) != 16:
            raise ValueError("incomplete draw readback")
        for i, (want, got) in enumerate(zip(self.expected, actual)):
            if want != got:
                raise ValueError(f"{self.fixture} readback mismatch ({i//4%2},{i//8}) "
                                 f"{'RGBA'[i%4]} expected {want}, got {got}")


def words(*values):
    return struct.pack(f"<{len(values)}I", *values)


def registration(base, stage, reg, code):
    header = bytearray(112)
    struct.pack_into("<II", header, 0, 0x34333231, 24)
    struct.pack_into("<Q", header, 16, base)
    struct.pack_into("<Q", header, 32, base + 0x1000 + 96)
    struct.pack_into("<II", header, 64, len(header), len(code))
    header[90], header[92] = stage, 2
    struct.pack_into("<4I", header, 96, reg, base >> 8, reg+1, 0)
    return [(base, code), (base + 0x1000, header)]


def submission(commands, resources):
    data = bytearray(struct.pack("<4s4IQIQI", b"PS5S", 1, 1, 1, 1, 1, len(resources), 0x1000, len(commands)))
    data += words(*commands) + bytes(24)
    for address, body in resources:
        data += struct.pack("<QI", address, len(body)) + body
    return bytes(data + words(zlib.crc32(data)))


def masked_constant(programs, vertex_base=0x50000, primitive=PRIMITIVE):
    def descriptor(base, count):
        return [base, 16 << 16, count, 0x4dfac]

    resources = registration(0x10000, 2, 0xc8, programs["primitive", primitive])
    resources += registration(0x20000, 1, 8, programs["pixel", CONSTANT])
    # The first two V# entries select XYUV and color. A separate pair of
    # indices selects the entries in the table. The viewport is 2 by 2.
    resources += [(0x30000, struct.pack("<4f", 2, 2, 0, 0)), (0x31000, words(2, 2, 0, 0)),
                  (0x40000, words(*descriptor(vertex_base, 3), *descriptor(0x51000, 3))),
                  (0x41000, words(0, 1)),
                  (0x50000, struct.pack("<12f", 0,0,0,0, 4,0,4,0, 0,4,0,4)),
                  (0x51000, bytes(48))]
    commands = []

    def write(op, reg, *values):
        commands.extend([0xc0000000 | len(values) << 16 | op << 8, reg, *values])

    write(0x79, 0x242, 4)
    write(0x76, 0xc8, 0x100, 0)
    write(0x76, 0x8b, 12 << 1, *descriptor(0x30000, 1), *descriptor(0x31000, 1),
          0x40000, 0, 0x41000, 0)
    color = (0.25, 0.5, 0.75, 0.125)
    write(0x76, 8, 0x200, 0, 0, 4 << 1, *struct.unpack("<4I", struct.pack("<4f", *color)))
    write(0x69, 0x1b3, 0, 0)
    write(0x69, 0x1b6, 0x8000)
    write(0x69, 0x1c5, 9)
    write(0x69, 0x8e, 0xb, 0xf)
    write(0x69, 0x318, 0x600)
    write(0x69, 0x390, 0)
    write(0x69, 0x3b0, 0x4001)
    write(0x69, 0x31c, 0x28)
    data = submission(commands + [0xc0012d00, 3, 2], resources)
    # XY spans twice the viewport, covering all four pixel centers. The
    # disabled blue channel retains the magenta clear value.
    expected = bytes(round(255*x) for x in (color[0], color[1], 1, color[3])) * 4
    return DrawCase("masked-constant", primitive, CONSTANT, len(commands), 32, data, expected, (0x10000, 0x20000))


def expectations(cases):
    by_key = {}
    for case in cases:
        if case.stage not in ("primitive", "pixel") or not case.fixture or len(case.expected) != 16:
            raise ValueError("invalid graphics expectation")
        key = (case.stage, getattr(case, case.stage), case.fixture)
        if by_key.setdefault(key, case) != case:
            raise ValueError("conflicting graphics expectation")
    return by_key


def verify(probe, programs):
    control = masked_constant(programs)
    cases = expectations([control])
    for case in cases.values():
        case.run(probe, False)
    for changed, reason in (
        (masked_constant(programs, primitive=UNVERIFIED_POS1),
         "translation: unverified vertex POS1 consumer for mask 4 at byte 100"),
        (masked_constant(programs, vertex_base=0x50004), "binding: missing_range"),
        (replace(control, primitive=control.pixel), "context: conflicting draw state"),
        (replace(control, entries=(0x10000, 0x21000)), "context: conflicting draw state"),
        (replace(control, wave=64), "context: conflicting draw state"),
        (replace(control, word=control.word-1), "context: conflicting draw state"),
    ):
        try:
            changed.run(probe, False)
        except ValueError as error:
            if str(error) != reason:
                raise
        else:
            raise ValueError(f"accepted invalid draw, expected {reason}")
    print("Verified draw context and POS1 translation rejection at byte 100")
    print("Rejected short binding, wrong stage, stale entry, wave and draw offset")
    covered = set()
    for (stage, digest, _), case in cases.items():
        actual = case.run(probe, True)
        if actual is None:
            if covered:
                raise ValueError("incomplete graphics execution")
            print("Metal unavailable, verified draw execution skipped")
            return 77
        case.check(actual)
        changed = replace(case, expected=bytes([case.expected[0] ^ 1]) + case.expected[1:])
        try:
            changed.check(actual)
        except ValueError as error:
            if "readback mismatch (0,0) R" not in str(error):
                raise
        else:
            raise ValueError("changed expected byte passed")
        covered.add((stage, digest))
    print(f"Matched graphics fixtures={len(cases)}, distinct programs={len(covered)}, changed byte detected")
    return 0
