"""Wrap two RDNA allocations in a generated triangle PS5S for offline testing."""
import argparse
from pathlib import Path
import struct
import zlib


def words(*values):
    return struct.pack(f"<{len(values)}I", *values)


def submission(vs, ps, constants, mode=4, origin=1, entry=0x200, control=0x4dfac, depth=0.5):
    commands = words(0xc0027600, 0xc8, 0x100, 0, 0xc0027600, 8, entry, 0,
                     0xc0047600, 12, 0x50000, 16 << 16, 2, control,
                     0xc0047600, 0x8c, 0x60000, 16 << 16, 1, 0x4dfac,
                     0xc0039f00, 0x30000, 0, 0x80000000, 1,
                     0xc0036400, 0x40000, 0, 0x80000000, 1,
                     0xc0012d00, 3, 2)
    data = words(0x53355350, 1, origin, 1, 1, 0x1000, 0, 4)
    for address, value in [(0x2000, commands), (0x10000, vs), (0x20000, ps)]:
        data += struct.pack("<QI", address, len(value)//4) + value
    for address, value in [(0x30000, words(0x1c5, mode)), (0x40000, words(0x242, 4)),
                           (0x50000, constants), (0x60000, struct.pack("<f", depth) + bytes(12))]:
        data += struct.pack("<QI", address, len(value)) + value
    return data + words(zlib.crc32(data))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("vertex", type=Path)
    parser.add_argument("pixel", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--mode", type=int, choices=[4, 9], required=True)
    parser.add_argument("--rgba", type=float, nargs=4, required=True)
    parser.add_argument("--depth", type=float, default=0.5)
    args = parser.parse_args()
    programs = []
    for path in (args.vertex, args.pixel):
        data = path.read_bytes()
        if not data or len(data) % 4 or len(data) > 65536:
            parser.error("expected 1 to 16384 aligned DWORDs per stage")
        programs.append(data)
    constants = struct.pack("<4f", *args.rgba) + bytes(16)
    data = submission(*programs, constants, mode=args.mode, depth=args.depth)
    with args.output.open("xb") as f:
        f.write(data)


if __name__ == "__main__":
    main()
