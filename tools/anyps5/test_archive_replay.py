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


def run(exe, data, reject=None, *, output=None):
    with tempfile.TemporaryDirectory() as temp:
        path = Path(temp) / "draw.ps5s"
        path.write_bytes(data)
        args = output or ["--probe-graphics"]
        result = subprocess.run([exe, path, *args], capture_output=True)
    if reject:
        assert result.returncode == 1 and not result.stdout and reject in result.stderr, result
        return
    if result.returncode == 77:
        sys.exit(77)
    assert result.returncode == 0, result.stderr
    if output:
        return struct.unpack("<I", result.stdout[:4])[0], list(struct.iter_unpack("<4I", result.stdout[4:]))
    return list(struct.iter_unpack("<4f", result.stdout))


def texture_draws(exe):
    # Export a constant UV (0,1). The sample selects G and A, then repeats GA.
    vs = vertex()[:-4] + words(0xf800020f, 0x09080908, 0xbf810000)
    ps = words(0xbefc030c, 0xc8180000, 0xc81c0100, 0xc8190001, 0xc81d0101,
               0xf09c0a08, 0x00400206, 0xbf8c3f70, 0x5e080702, 0xf8001c0f,
               0x404, 0xbf810000)
    image = [0x700, (56 << 20) | (3 << 30), (1 << 31) | (7 << 14) | 1,
             0x90000fac, 63, 0, 0, 0]
    sampler = [0x92, 0, 0, 0]
    texture = bytes(7*256) + bytes([0, 255, 0, 0]) + bytes(252)

    def draw(shader=ps, user=image+sampler, data=texture, stage=vs, inputs=2):
        return submission(stage, shader, bytes(32), pixel_user=user, interpolators=1,
                          inputs=inputs, resources=[(0x70000, data),
                          (0x80000, bytes(32) + words(*image))])

    pixels = run(exe, draw())
    assert pixels == [(1., 0., 1., 0.) if i//8 > i%8 else (0.,)*4 for i in range(64)]
    # Load T# from a table via s[0:1] into s[0:7] after M0 is initialized.
    indirect = ps[:4] + words(0xf40c0000, 0xfa000020, 0xbf8cc07f) + ps[4:]
    assert run(exe, draw(indirect, [0x80000] + [0]*7 + sampler)) == pixels
    run(exe, draw(stage=vertex()), b"unmatched_varying")
    run(exe, draw(inputs=1), b"unsupported_pixel_inputs")
    run(exe, draw(user=image+[0]*4), b"unsupported_sampler")
    run(exe, draw(data=texture[:-4]), b"missing_range")


def counter_draws(exe):
    # A normal float bit pattern for every nonzero count avoids subnormal
    # flushing when the old values pass through the RGBA32Float attachment.
    step = 0x01000000
    output = ["--probe-graphics-counter", str(0x70000)]
    for base, returns in ((0, False), (0, True), (4, False), (8, True), (20, False), (24, True)):
        ps = words(0x7e0002ff, step, 0x7e080280, 0xe0c86000 if returns else 0xe0c82000,
                   0x80000004 | ((base // 4) << 16), 0xbf8c3f70, 0xf800180f, 0, 0xbf810000)
        user = [0]*base + [0x70000, 4 << 16, 1, 0x1014fac]
        data = submission(vertex(), ps, bytes(32), mode=9, pixel_user=user)
        if base:
            short = submission(vertex(), ps, bytes(32), mode=9, pixel_user=user[:-1])
            run(exe, short, b"unsupported output binding", output=output)
            wrong = submission(vertex(), ps, bytes(32), mode=9, pixel_user=user[-4:] + [0]*base)
            run(exe, wrong, b"unsupported_buffer_stride", output=output)
        run(exe, data, b"unproven writable buffer")
        run(exe, data, b"output_alias", output=[output[0], str(0x50000)])
        count, pixels = run(exe, data, output=output)
        covered = [p for i, p in enumerate(pixels) if i//8 > i%8]
        assert count == 28 * step and len(covered) == 28
        assert sorted(covered) == [(step * (n if returns else 1),)*4 for n in range(28)]


def store_draws(exe):
    # Exercise every channel independently. At (0,7) the fixture triangle
    # covers one sample. A clipped triangle must leave both outputs clear.
    for image, base in ((False, 0), (False, 12), (True, 0), (True, 24)):
        output = ["--probe-graphics-image" if image else "--probe-graphics-buffer", str(0x70000)]
        user = [0]*base + ([0x700, 56 << 20, 1 << 31, 0x90000fac, 63, 0, 0, 0] if image
                           else [0x70000, 4 << 16, 1, 0x1014fac])
        for channel in range(4 if image else 1):
            moves = [0x7e000280 | (i << 17) | (0x72 if i == channel else 0) for i in range(6)]
            if image and base:
                moves = [0x7e0402f0, 0x7e0602f0, 0x7e081102, 0x7e0a1103] + moves[:4]
            store = [0xf0200f08, 4] if image else [0xe0102000, 0x80000004]
            store[1] |= (base // 4) << 16
            ps = words(*moves, *store, 0xf800180f, 0x03020100, 0xbf810000)
            def draw(depth):
                return submission(vertex(True), ps, bytes(32), mode=9, pixel_user=user, depth=depth)
            run(exe, draw(0.5), b"unproven writable")
            if image and base and channel == 0:
                def check_binding(binding, reason):
                    data = submission(vertex(True), ps, bytes(32), mode=9, pixel_user=binding)
                    run(exe, data, reason, output=output)
                check_binding(user[:-1], b"unsupported image binding")
                check_binding(user[-8:] + [0]*base, b"image binding mismatch")
                run(exe, draw(0.5), b"output_alias", output=[output[0], str(0x50000)])
            value, pixels = run(exe, draw(0.5), output=output)
            assert value == (255 << (8*channel) if image else 0x3f800000)
            expected = tuple(0x3f800000 if i == channel else 0 for i in range(4))
            assert pixels == [expected if n == 56 else (0,)*4 for n in range(64)]
            assert run(exe, draw(2.0), output=output) == (0, [(0,)*4]*64)


def main(exe):
    counter_draws(exe)
    store_draws(exe)
    texture_draws(exe)
    # Read the second float4, truncate two pairs to half, export compressed.
    ps = words(0xf4280100, 0xfa000010, 0xbf8cc07f, 0xd52f0002, 0xa04,
               0xd52f0003, 0xe06, 0xf8001c0f, 0x302, 0xbf810000)
    for rgba in [(0.25, 0.5, 0.75, 1.0), (1.0, -0.25, 0.125, 0.5)]:
        constants = bytes(16) + struct.pack("<4f", *rgba)
        pixels = run(exe, submission(vertex(), ps, constants))
        assert len(pixels) == 64 and pixels[56] == rgba and pixels[7] == (0.,)*4
        assert set(pixels) == {rgba, (0.,)*4}
    # Resolve a V# through s[0:1]+32 into s[8:11], then read the
    # second float4 through that descriptor, independent of the vertex slot.
    nested = words(0xf4080200, 0xfa000020, 0xbf8cc07f, 0xf4280104) + ps[4:]
    table = bytes(32) + words(0x50000, 16 << 16, 2, 0x4dfac)
    def nested_draw(data):
        return submission(vertex(True), nested, constants, pixel_user=[0x80000, 0],
                          resources=[(0x80000, data)])
    assert run(exe, nested_draw(table)) == pixels
    run(exe, nested_draw(table[:-4]), b"missing_range")
    assert run(exe, submission(vertex(True), ps, constants)) == pixels
    clipped = run(exe, submission(vertex(True), ps, constants, depth=2.0))
    assert clipped == [(0.,)*4] * 64
    # An otherwise valid prologue using s9 overwrites a descriptor word.
    overwritten = vertex(True, count_register=9)
    run(exe, submission(overwritten, ps, constants), b"unsupported scalar memory dataflow")
    run(exe, submission(vertex(), ps, constants, origin=2), b"generated_only")
    run(exe, submission(vertex(), ps, constants, entry=1), b"invalid_graphics_entry")
    run(exe, submission(vertex(), ps, constants, mode=9), b"unsupported pixel")
    run(exe, submission(vertex(), ps, constants[:16]), b"missing_range")
    run(exe, submission(vertex(), ps, constants, control=0), b"unsupported_buffer_control")


if __name__ == "__main__":
    main(sys.argv[1])
