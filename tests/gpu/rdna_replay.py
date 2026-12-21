"""PS5S replay with gfx1030 machine code and two strided buffer descriptors."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import zlib


def words(*values):
    return struct.pack(f"<{len(values)}I", *values)


# Assembled from indexed.s. This test runs without an assembler installed.
mask = 0xa50ff05a
code = words(0xe0302000, 0x80000100, 0xbf8c3f70, 0x3a0202ff, mask,
             0xe0702000, 0x80010100, 0xbf810000)
if len(sys.argv) == 3:
    assembled = Path(sys.argv[2]).read_bytes()
    if assembled != code:
        raise RuntimeError("indexed.s does not match the checked gfx1030 instruction words")
    code = assembled
entry = 0x123400001100
src = 0x482100002010
dst = 0x482100004020
lanes = 67
records = lanes + 2
source = bytearray([0x92] * (records * 16))
original = bytes([0x5a] * (records * 8))
expected = bytearray(original)
for i in range(lanes):
    value = i * 0x1010101
    struct.pack_into("<I", source, 16*i, value)
    struct.pack_into("<I", expected, 8*i, value ^ mask)


def descriptor(base, stride, control=0x01014fac):
    return [base & 0xffffffff, (stride << 16) | (base >> 32), records, control]


def sync(offset):
    nop = 0x10000 + 4 * (offset + 4)
    label = (nop + 11) & ~7
    return (
        0xc0004600, 0x410, 0xc0004600, 46,
        0xc0081000, *([0] * 9),
        0xc0033700, 0x100200, label, 0, 0,
        0xc0064900, 0x52d, 0x20010000, label, 0, 1, 0, 0,
        0xc0027904, 0x342, 0xc8010000, label,
        0xc0053c00, 0x13, label, 0, 1, 0xffffffff, 0x19,
        0xc0017904, 0x342, 0xc8000000,
        0xc0065800, 0x80000000, ((label & 255) + 287) >> 8, 0, label >> 8, 0, 0x19, 0x9000,
        0xc0065800, 0x7fc0, 0xfffffffe, 0xff, 1, 0, 0x19, 0x320)


def capture(*, flags=0x41, count=1, program=code, high=entry >> 40,
            address=dst, size=len(original), control=0x01014fac, layout=16,
            origin=1, tail=(), omit=False, extra=()):
    commands = words(
        0xc0037600, 0x207, lanes, 1, 1,
        0xc0027600, 0x20c, (entry >> 8) & 0xffffffff, high,
        0xc0027600, 0x212, 0, layout,
        0xc0087600, 0x240, *descriptor(src, 16), *descriptor(address, 8, control),
        *extra, 0xc0031500, count, 1, 1, flags, *tail)
    # The shader entry and both descriptors point inside larger snapshots.
    resources = [(src-16, bytes(16)+source), (dst-32, bytes(32)+original[:size])]
    if not omit:
        resources.append((entry-256, bytes([0xff])*256 + program))
    data = bytearray(struct.pack("<4s4IQI", b"PS5S", 1, origin, 7, 9, 0x4000, len(resources)))
    data += struct.pack("<QI", 0x10000, len(commands)//4) + commands + bytes(24)
    for base, payload in resources:
        data += struct.pack("<QI", base, len(payload)) + payload
    return data + words(zlib.crc32(data))


def run(path, reject=None, **args):
    path.write_bytes(capture(**args))
    result = subprocess.run([sys.argv[1], path, "--rdna-compute"],
                            capture_output=True, timeout=15)
    if reject:
        if result.returncode != 1 or result.stdout or reject not in result.stderr:
            raise RuntimeError((args, reject, result.stderr))
    elif result.returncode == 77:
        sys.exit(77)
    elif result.returncode or result.stdout != expected:
        raise RuntimeError((args, "wrong buffer or padding", result.stderr))


with tempfile.TemporaryDirectory() as directory:
    path = Path(directory) / "indexed.ps5s"
    run(path)
    run(path, count=lanes, flags=0x61)
    run(path, origin=2)  # File metadata alone confers no live execution credit.
    before = sync(23)
    after = sync(28 + len(before))
    run(path, extra=before, tail=after)
    run(path, b"incomplete_sync", extra=before, tail=after[:-8])
    run(path, b"workload_order", tail=sync(28) + (0xc0017600, 0x207, lanes))
    run(path, b"single_workgroup", count=2)
    run(path, b"single_workgroup", flags=0x61)
    run(path, b"unsupported_compute_layout", layout=14)
    run(path, b"invalid_compute_entry", high=0x100)
    run(path, b"missing_range", omit=True)
    run(path, b"missing_range", size=len(original)-1)
    run(path, b"unsupported_buffer_control", control=0x01014fad)
    run(path, b"compute_alias", address=src+16)
    run(path, b"workload_order", tail=(0xc0012d00, 3, 2))
    run(path, b"unsupported_register", extra=(0xc0017600, 7, 1))
    run(path, b"truncated_shader offset=3", program=code[:16])
    run(path, b"unsupported_compute_layout offset=3",
        program=code[:12] + words(0x7e0802ff, 0x12345678) + code[12:])
    run(path, b"rdna_buffer_order offset=0", program=words(0x7e0002ff, mask, 0x05000001))


def check_stream(root):
    # Dispatch A writes an allocation larger than PS5S v1. Dispatch B has
    # no local copy and reads A's actual output on another queue. XOR twice
    # recovers the input dwords. Destination padding must stay untouched.
    import json
    journal = b"PS5GPU 1\n"
    final = dst + (8 << 20)
    initial = bytes([0x5a]) * (5 << 20)
    for i, (read, stride, write) in enumerate([(src, 16, dst), (dst, 8, final)], 1):
        folder = root / str(i)
        folder.mkdir()
        output = descriptor(write, 8)
        if i == 1:
            output[2] = len(initial) // 8
        commands = words(0xc0037600, 0x207, lanes, 1, 1,
                         0xc0027600, 0x20c, (entry >> 8) & 0xffffffff, entry >> 40,
                         0xc0027600, 0x212, 0, 16,
                         0xc0087600, 0x240, *descriptor(read, stride), *output,
                         0xc0031500, 1, 1, 1, 0x41)
        resources = [(entry, code), (src, source) if i == 1 else (final, original)]
        data = bytearray(struct.pack("<4s4IQI", b"PS5S", 1, 1, i, 1, 0x4000, len(resources)))
        data += struct.pack("<QI", 0x10000, len(commands)//4) + commands + bytes(24)
        for base, payload in resources:
            data += struct.pack("<QI", base, len(payload)) + payload
        checksum = zlib.crc32(data)
        (folder / "frame.ps5s").write_bytes(data + words(checksum))
        ranges = struct.pack("<4Q", 1, 0, dst, len(initial)) + initial if i == 1 else bytes(16)
        (folder / "ranges.bin").write_bytes(ranges)
        journal += f"submit {i} {i} 1 {checksum} {zlib.crc32(ranges)}\nretire {i}\n".encode()
    journal += f"end 2 {zlib.crc32(journal)}\n".encode()
    (root / "stream.ps5gpu").write_bytes(journal)
    result = subprocess.run([sys.argv[1], root, "--render", "--output", root / "frames"],
                            capture_output=True, timeout=20)
    assert result.returncode == 0, result
    a, b, summary = map(json.loads, result.stdout.splitlines())
    reference = bytearray(original)
    for lane in range(lanes):
        reference[8*lane:8*lane+4] = source[16*lane:16*lane+4]
    assert a["writes"] == [dict(address=dst, bytes=len(initial),
                                crc32=zlib.crc32(expected + initial[len(expected):]))]
    assert b["writes"] == [dict(address=final, bytes=len(reference), crc32=zlib.crc32(reference))]
    assert summary["frames"] == 0 and summary["submissions"] == 2


with tempfile.TemporaryDirectory() as directory:
    check_stream(Path(directory))
