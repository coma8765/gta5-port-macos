"""Run a gfx1030 pixel shader twice with a generated PS5S and vertex control."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import zlib


def pack(*words):
    return struct.pack(f"<{len(words)}I", *words)


def fp(value):
    return struct.unpack("<I", struct.pack("<f", value))[0]


commands = 0x100000000
shader = 0x123400010000
texture, first, second = 0x40000, 0x50000, 0x60000
program = pack(0xf0800f08, 0x00400200, 0xbf8c3f70, 0x100404f0, 0x100606f0,
               0x100808f0, 0xf800180f, 0x05040302, 0xbf810000)
if len(sys.argv) >= 3 and Path(sys.argv[2]).read_bytes() != program:
    raise RuntimeError("pixel.s assembly mismatch")


def barrier(at):
    # Surface event pair followed by the aligned scratch label and two acquires.
    label = (at + 16 + 11) & ~7
    lo, hi = label & 0xffffffff, label >> 32
    return [0xc0004600, 0x410, 0xc0004600, 46, 0xc0081000, *([0]*9),
            0xc0033700, 0x100200, lo, hi, 0,
            0xc0064900, 0x52d, 0x20010000, lo, hi, 1, 0, 0,
            0xc0027904, 0x342, 0xc8010000 | hi, lo,
            0xc0053c00, 0x13, lo, hi, 1, 0xffffffff, 0x19,
            0xc0017904, 0x342, 0xc8000000,
            0xc0065800, 0x80000000, ((label & 255)+287)//256, 0,
            (label >> 8) & 0xffffffff, label >> 40, 0x19, 0x9000,
            0xc0065800, 0x7fc0, 0xfffffffe, 0xff, 1, 0, 0x19, 0x320]


def capture(sync=True, sampler=0x92, origin=1, source=texture, entry=shader,
            pixel=program, late=(), corrupted=False):
    # Decode indirect context and user config tables, followed by direct SH runs.
    cx = pack(0x318, first >> 8, 0x390, 0, 0x31b, 0, 0x31c, 0x8028,
              0x31d, 0, 0x3b0, (63 << 14) | 63, 0x3b8, 0x09000000,
              0x10f, fp(32), 0x110, fp(32), 0x111, fp(-32), 0x112, fp(32),
              0x113, fp(1), 0x114, 0, 0x94, 0x80000000, 0x95, 0x00400020,
              0x1e0, 0)
    words = [0xc0039f00, 0x1000, 0, 0x80000000, len(cx)//8,
             0xc0036400, 0x2000, 0, 0x80000000, 1,
             0xc0107600, 8, (entry >> 8) & 0xffffffff, entry >> 40, 1, 24,
             source >> 8, 0xc3800000, 0x800fc00f, 0x90000fac, 0, 0, 0, 0,
             sampler, 0, 0, 0, 0xc0012d00, 3, 2]
    if sync:
        sequence = barrier(commands+4*len(words))
        if corrupted:
            sequence[-1] ^= 1
        words.extend(sequence)
    words.extend([0xc0039f00, 0x3000, 0, 0x80000000, 2,
                  0xc0017600, 12, first >> 8, 0xc0012d00, 3, 2, *late])
    resources = [(0x1000, cx), (0x2000, pack(0x242, 4)),
                 (0x3000, pack(0x318, second >> 8, 0x95, 0x00400040)),
                 (texture, bytes([240, 128, 64, 255])*4096),
                 (first, bytes([16, 64, 160, 255])*4096),
                 (second, bytes([4, 8, 12, 255])*4096)]
    data = bytearray(struct.pack("<4s4IQI", b"PS5S", 1, origin, 2, 1, 0x4000, len(resources)))
    for address, body in [(commands, pack(*words)), (0x8000, pack(0x01030000, 0x01030100, 0x01030001)),
                          (shader, pixel)]:
        data += struct.pack("<QI", address, len(body)//4) + body
    for address, body in resources:
        data += struct.pack("<QI", address, len(body)) + body
    return data + pack(zlib.crc32(data))


def run(path, error=None, **args):
    path.write_bytes(capture(**args))
    result = subprocess.run([sys.argv[1], path, "--rdna-pixel"], capture_output=True, timeout=15)
    if error:
        if result.returncode != 1 or result.stdout or error not in result.stderr:
            raise RuntimeError((args, error, result.stderr))
    elif result.returncode == 77:
        sys.exit(77)
    elif result.returncode or len(result.stdout) != 16384:
        raise RuntimeError(("missing RGBA8 target", result.stderr))
    return result.stdout


with tempfile.TemporaryDirectory() as directory:
    path = Path(directory) / "pixel.ps5s"
    data = run(path)
    if run(path) != data:
        raise RuntimeError("replay changed across sessions")
    for y in range(64):
        for x in range(64):
            if x+y == 63:
                continue
            color = (4, 8, 12, 255) if x+y > 63 else (
                (60, 32, 16, 255) if x < 32 else (8, 32, 80, 255))
            start = (64*y+x)*4
            if data[start:start+4] != bytes(color):
                raise RuntimeError((x, y, data[start:start+4], color))
    run(path, b"missing_acquire", sync=False)
    run(path, b"unsupported_sync", corrupted=True)
    run(path, b"generated_only", origin=2)
    run(path, b"unsupported_sampler", sampler=0)
    run(path, b"texture_target_alias", source=first)
    run(path, b"invalid_pixel_entry", entry=shader+256)
    run(path, b"missing_pixel_end", pixel=program[:-4]+pack(0))
    run(path, b"unsupported_operation", late=(0xc000ff00, 0))
    if len(sys.argv) == 4:
        output = Path(sys.argv[3])
        output.mkdir(exist_ok=True)
        (output / "pixel.ps5s").write_bytes(capture())
        (output / "pixel.rgba").write_bytes(data)
