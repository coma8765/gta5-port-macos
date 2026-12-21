"""Generated PS5S integration fixture for the optional diagnostic renderer."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
from archive_fixture import submission


def words(*values):
    return struct.pack(f"<{len(values)}I", *values)


def vertex(load_z=False, count_register=12):
    # Generate a passthrough primitive with an independent register allocation.
    # The three vertex IDs map to (-1,-1), (1,-1), (-1,1).
    def sop(op, dst, x, y):
        return op | (dst << 16) | (y << 8) | x

    code = [sop(0x87000000, count_register, 3, 255), 255,
            sop(0x93800000, 13, 3, 255), 0x80008,
            sop(0x8f000000, 14, 13, 140), sop(0x88000000, 124, 14, count_register),
            0xbf900009, sop(0x81800000, 14, 192, 13), sop(0x90800000, 126, 193, 14),
            0xf8000941, 0, 0xbf8cff0f, sop(0x81800000, 14, 192, count_register),
            sop(0x90800000, 126, 193, 14),
            0x36000000 | (6 << 17) | (5 << 9) | 129,
            0x2c000000 | (7 << 17) | (5 << 9) | 129]
    for v in (6, 7):
        code.extend([0x7e000c00 | (v << 17) | (256+v), 0xd5410000 | v,
                     244 | ((256+v) << 9) | (243 << 18)])
    if load_z:
        # A vertex constant and pixel constant may both bind slot zero.
        code.extend([0xf4201a84, 0xfa000000, 0xbf8cc07f, 0x7e10026a])
    else:
        code.append(0x7e100280)
    return words(*code, 0x7e1202f2, 0xf80008cf, 0x09080706, 0xbf810000)


def run(exe, data, reject=None):
    with tempfile.TemporaryDirectory() as temp:
        path = Path(temp) / "draw.ps5s"
        path.write_bytes(data)
        result = subprocess.run([exe, path, "--probe-graphics"], capture_output=True)
    if reject:
        assert result.returncode == 1 and not result.stdout and reject in result.stderr, result
        return
    if result.returncode == 77:
        sys.exit(77)
    assert result.returncode == 0, result.stderr
    return list(struct.iter_unpack("<4f", result.stdout))


def main(exe):
    # Read the second float4, truncate two pairs to half, export compressed.
    ps = words(0xf4280100, 0xfa000010, 0xbf8cc07f, 0xd52f0002, 0xa04,
               0xd52f0003, 0xe06, 0xf8001c0f, 0x302, 0xbf810000)
    for rgba in [(0.25, 0.5, 0.75, 1.0), (1.0, -0.25, 0.125, 0.5)]:
        constants = bytes(16) + struct.pack("<4f", *rgba)
        pixels = run(exe, submission(vertex(), ps, constants))
        assert len(pixels) == 64 and pixels[56] == rgba and pixels[7] == (0.,)*4
        assert set(pixels) == {rgba, (0.,)*4}
    assert run(exe, submission(vertex(True), ps, constants)) == pixels
    clipped = run(exe, submission(vertex(True), ps, constants, depth=2.0))
    assert clipped == [(0.,)*4] * 64
    # An otherwise valid prologue using s9 overwrites a descriptor word.
    overwritten = vertex(True, count_register=9)
    run(exe, submission(overwritten, ps, constants), b"unsupported vertex")
    run(exe, submission(vertex(), ps, constants, origin=2), b"generated_only")
    run(exe, submission(vertex(), ps, constants, entry=1), b"invalid_graphics_entry")
    run(exe, submission(vertex(), ps, constants, mode=9), b"unsupported pixel")
    run(exe, submission(vertex(), ps, constants[:16]), b"missing_range")
    run(exe, submission(vertex(), ps, constants, control=0), b"unsupported_buffer_control")


if __name__ == "__main__":
    main(sys.argv[1])
