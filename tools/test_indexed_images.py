"""Offline generated controls for indexed program association after image stores."""
import argparse
from pathlib import Path
import struct
import subprocess
import zlib

from test_analyze_shaders import raw, shader_header


def registration(base, stage, slot, code):
    header = shader_header(stage, slot)
    struct.pack_into('<Q', header, 16, base)
    struct.pack_into('<Q', header, 32, base + 0x800 + 96)
    struct.pack_into('<I', header, 68, len(code))
    struct.pack_into('<I', header, 100, base >> 8)
    return [(base + 0x800, header), (base, code)]


def fixture():
    # Assemble the two coordinates, scalar load, waits, moves and image store.
    def coord(axis):
        return 0xd7460004 + axis, (12 + axis) | (131 << 9) | ((256 + axis) << 18)

    def mov(dst, src):
        return 0x7e000200 | (dst << 17) | src

    code = raw(*coord(0), 0xf4280404, 125 << 25, *coord(1), mov(6, 14), 0xbf8cc07f,
               *(mov(i, 16+i) for i in range(4)), 0xf0200f28, 4, 0xbf810000, 0)
    graphics = raw(0x7e000280, 0xbf810000, 0, 0)
    resources = dict(registration(0x10000, 0, 0x20c, code) +
                     registration(0x20000, 2, 0xc8, graphics) +
                     registration(0x30000, 1, 8, graphics) +
                     registration(0x40000, 2, 0xc8, raw(0x7e000281, 0xbf810000, 0, 0)))
    controls = raw(0x20c, 0x100, 0x20d, 0, 0x212, 1, 0x213, 0xb98,
                   0x207, 8, 0x208, 8, 0x209, 1, 0x228, 0)
    resources.update({0x50000: controls, 0x50100: controls, 0x60000: bytes(16),
                      0x70000: bytes(16), 0x80000: raw(8, 0x300, 9, 0, 0xc8, 0x200, 0xc9, 0),
                      0x80100: raw(0xc8, 0x400, 0xc9, 0)})

    def table(address, count):
        return [0xc0036300, address, 0, 0x80000000, count]

    def launch(address, dest, cb):
        # 128 x 128 BGRA8 occupies exactly 64 KiB. Adjacent outputs are disjoint.
        return (table(address, 8) + [0xc00c7600, 0x240, dest >> 8, (3 << 30) | (56 << 20),
                (127 << 14) | 31, 0xd1b00f2e, 0, 0, 0, 0, cb, 16 << 16, 1, 0x4dfac,
                0xc0031500, 16, 16, 1, 0x41, 0xc0004600, 0x407,
                0xc0065800, 0, 0xffffffff, 0xff, 0, 0, 25, 0x103c0])

    prefix = launch(0x50000, 0xa0000, 0x60000) + launch(0x50100, 0xb0000, 0x70000)
    wait = [0xc0021018, 1, 0, 0]
    setup = [0xc0002f00, 1, 0xc0017a00, 0x20000243, 0x400]
    draw = [0xc0042700, 3, 0x9000, 0, 3, 0]
    end = [0xc004105c, 1, 0, 1, 0, 0, 0xc0064900, 0x528, 0x42000000, 0x9000, 0, 0, 0, 0]
    draws = setup + table(0x80000, 4) + draw * 2 + table(0x80100, 2) + draw
    return prefix + wait + draws + end, resources


def check(probe, name, words, resources, success=False, shift=0):
    data = bytearray(struct.pack('<4s4IQIQI', b'PS5S', 1, 2, 1, 1, 1, len(resources), 0x90000, len(words)))
    data += raw(*words) + bytes(24)
    for address, body in resources.items():
        data += struct.pack('<QI', address, len(body)) + body
    data += raw(zlib.crc32(data))
    lines = subprocess.run([probe, '--no-metal', '--steps-submission'], input=data,
                           check=True, capture_output=True).stdout.decode().splitlines()
    if success:
        assert lines[0] == f'blocked\t{68+shift}\tunsupported_operation', (name, lines)
        assert lines[1].split()[3:] == [str(i+shift) for i in (82, 88, 99)], (name, lines)
        # Resource positions derive from the registrations above, independently
        # of the probe's SH tracking. Only the last primitive changes.
        assert lines[2].split() == 'pairs 2 3 4 5 2 3 4 5 6 7 4 5'.split(), (name, lines)
    else:
        assert len(lines) == 2 and lines[1].startswith(('indexed\t', 'unplanned')), (name, lines)


def main(probe):
    words, resources = fixture()
    check(probe, 'adjacent', words, resources, True)
    for name, index, value in [
            ('duplicate output', 41, 0xa00), ('code', 7, 0x100), ('graphics', 7, 0x400),
            ('later constants', 7, 0x700), ('table', 7, 0x800), ('commands', 7, 0x900),
            ('short x', 20, 15), ('large y', 55, 17), ('z', 22, 2), ('threads', 23, 0x61),
            ('slice', 11, 1), ('stride', 16, 0), ('missing input', 49, 0xc0000),
            ('wrong flush', 33, 0), ('missing control', 38, 7)]:
        changed = words.copy()
        changed[index] = value
        check(probe, name, changed, resources)
    check(probe, 'dispatch after wait', words[:34] + words[68:72] + words[34:68] + words[72:], resources)
    check(probe, 'partial output overlap', words[:9] + [(127 << 14) | 63] + words[10:20] +
          [32] + words[21:], resources)
    stale = resources[0x50100][:-16] + resources[0x50100][-8:]
    check(probe, 'inherited z', words[:38] + [7] + words[39:], resources | {0x50100: stale})
    check(probe, 'larger constant range', words, resources | {0x70000: bytes(32)})
    check(probe, 'split constant range', words, resources | {0x70000: bytes(8), 0x70008: bytes(8)})
    check(probe, 'split table', words, resources | {0x50100: resources[0x50100][:32],
                                                   0x50120: resources[0x50100][32:]})
    release = [0xc0064900, 0x528, 0x40000000, 0xc0000, 0, 1, 0, 0]
    check(probe, 'adjacent release', release + words, resources, True, shift=8)
    release[3] = 0x40000
    check(probe, 'between draws', words[:94] + release + words[94:], resources)
    for address in (0x10000, 0x10800, 0x40000, 0x60000, 0x70000, 0x50100, 0x80100):
        for trim in (0, 4):
            changed = resources.copy()
            if trim:
                changed[address] = changed[address][:-trim]
            else:
                del changed[address]
            check(probe, ('missing or partial', address, trim), words, changed)
    for address, offset in [(0x10000, 48), (0x10800, 90), (0x10800, 108), (0x10800, 32),
                            (0x50100, 4), (0x50100, 28), (0x50100, 36), (0x50100, 60),
                            (0x80100, 12)]:
        changed = bytearray(resources[address])
        changed[offset] ^= 1
        check(probe, ('mutated', address, offset), words, resources | {address: changed})
    duplicate = bytearray(resources[0x10800])
    struct.pack_into('<Q', duplicate, 32, 0xc0060)
    check(probe, 'ambiguous', words, resources | {0xc0000: duplicate})
    for address in (0x10000, 0x10800, 0x40000, 0x40800, 0x50100, 0x70008, 0x80100, 0x90000, 0xafff8):
        release = [0xc0064900, 0x528, 0x40000000, address, 0, 1, 0, 0]
        check(probe, 'prior write', release + words, resources)
        check(probe, 'later write', words[:-14] + release + words[-14:], resources, True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--probe', type=Path, required=True)
    main(parser.parse_args().probe.resolve())
