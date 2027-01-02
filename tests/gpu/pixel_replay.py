"""Compare a gfx1030 shader pair with the generated vertex control on identical draws."""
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
if sys.argv[1] != "--publications" and len(sys.argv) >= 3 and Path(sys.argv[2]).read_bytes() != program:
    raise RuntimeError("pixel.s assembly mismatch")


vertex_shader = 0x432100080000
vertex_buffer = 0x512300070010
vertex_program = pack(0xe0382000, 0x80000100, 0xbf8c3f70, 0x7e0a0280, 0x7e0c02f2,
                      0xf80008cf, 0x06050201, 0xf8000203, 0x00000403, 0xbf810000)
if len(sys.argv) >= 5 and Path(sys.argv[4]).read_bytes() != vertex_program:
    raise RuntimeError("vertex.s assembly mismatch")


attribute_program = pack(0xe00c2000, 0x80000100, 0xe00c2000, 0x80010500, 0xbf8c3f70,
                         0xf80008cf, 0x04030201, 0xf8000203, 0x00000605, 0xbf810000)
if len(sys.argv) >= 6 and Path(sys.argv[5]).read_bytes() != attribute_program:
    raise RuntimeError("attribute.s assembly mismatch")


def attributes(w=2):
    # XYZW and normalized RGBA share a 32-byte stride. RG maps the image
    # directly and BA mirrors both axes. Poison the unused twelve bytes.
    corners = [(-2,2), (2,2), (-2,-2), (2,2), (2,-2), (-2,-2)]
    data = bytearray()
    for x, y in corners:
        u, v = (255 if x > 0 else 0), (255 if y < 0 else 0)
        data += struct.pack("<4f4B", x, y, 0, w, u, v, 255-u, 255-v) + bytes([0xfe])*12
    return data


def quadrants(redirect_last=False):
    # Four nonoverlapping quads. Sample away from boundaries, so changing
    # only the last six records redirects the bottom-right quadrant.
    data = bytearray()
    for top in (1, 0):
        for left in (-1, 0):
            u = 64 if left == -1 or (redirect_last and top == 0) else 192
            v = 64 if top else 192
            for x, y in ((0,0), (1,0), (0,1), (1,0), (1,1), (0,1)):
                data += struct.pack("<4f4B", left+x, top-y, 0, 1, u, v, 255-u, 255-v)
                data += bytes([0xa5])*12
    return data


def descriptors(base, position=0x4dfac, color=0x38fac, capacity=6):
    def view(address, control):
        return [address & 0xffffffff, (32 << 16) | (address >> 32), capacity, control]
    return view(base, position) + view(base + 16, color)


def vertices(right=1, fixed_uv=False, rectangle=False):
    # Strided XYUV records. Poison the padding so a packed read would fail.
    records = [(-1, 1, 0, 0), (right, 1, 1, 0), (-1, -1, 0, 1)]
    if rectangle:
        records.extend([(right, 1, 1, 0), (right, -1, 1, 1), (-1, -1, 0, 1)])
    if fixed_uv:
        records = [(x, y, 0.75, 0.125) for x, y, _, _ in records]
    return b"".join(struct.pack("<4f", *r) + bytes([0xff])*8 for r in records)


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


def capture(sync=True, frame_prefix=(), sampler=0x92, origin=1, source=texture, entry=shader,
            pixel=program, late=(), corrupted=False, vertex=None, vs_entry=vertex_shader,
            vs_layout=8, buffer=vertex_buffer, stride=24, records=3, payload=vertices(),
            rebind=(), second_source=first, table_in_target=False, vertex_prefix=0, counts=(3, 3),
            vs_rsrc1=1, views=None, image=None, attachment=None, write_pixel=None,
            bases=(None, None), extra_context=(), serial=1,
            second_image=bytes([4, 8, 12, 255])*4096):
    # For the vertex rebind test, restrict the producer to a single texel
    # and restore the full scissor before issuing the consuming draw.
    tl, br = 0x80000000, 0x00400020
    table = pack(0x318, second >> 8, 0x95, 0x00400040)
    if write_pixel is not None:
        x, y = write_pixel
        tl = 0x80000000 | (y << 16) | x
        br = ((y + 1) << 16) | (x + 1)
        table += pack(0x94, 0x80000000)
    # Decode indirect context and user config tables, followed by direct SH runs.
    cx = pack(0x318, first >> 8, 0x390, 0, 0x31b, 0, 0x31c, 0x8028,
              0x31d, 0, 0x3b0, (63 << 14) | 63, 0x3b8, 0x09000000,
              0x10f, fp(32), 0x110, fp(32), 0x111, fp(-32), 0x112, fp(32),
              0x113, fp(1), 0x114, 0, 0x94, tl, 0x95, br,
              0x1e0, 0, *extra_context)
    words = [0xc0039f00, 0x1000, 0, 0x80000000, len(cx)//8,
             0xc0036400, 0x2000, 0, 0x80000000, 1,
             0xc0107600, 8, (entry >> 8) & 0xffffffff, entry >> 40, 1, 24,
             source >> 8, 0xc3800000, 0x800fc00f, 0x90000fac, 0, 0, 0, 0,
             sampler, 0, 0, 0]
    words[:0] = frame_prefix
    if vertex is not None:
        bindings = views if views is not None else [
            buffer & 0xffffffff, (stride << 16) | (buffer >> 32), records, 0x01014fac]
        words.extend([0xc0007600 | ((4 + len(bindings)) << 16), 0x48,
                      (vs_entry >> 8) & 0xffffffff, vs_entry >> 40, vs_rsrc1, vs_layout, *bindings])
    base_tables = []

    def set_base(index):
        # UC pairs are loaded from captured memory. No packet means the
        # previous draw's value persists, including a nonzero base.
        if bases[index] is None:
            return []
        address = 0x2100 + 8*index
        base_tables.append((address, pack(0x24a, bases[index])))
        return [0xc0036400, address, 0, 0x80000000, 1]

    words.extend([*set_base(0), 0xc0012d00, counts[0], 2])
    if sync:
        sequence = barrier(commands+4*len(words))
        if corrupted:
            sequence[-1] ^= 1
        words.extend(sequence)
    if len(counts) == 2:
        words.extend([0xc0039f00, first if table_in_target else 0x3000, 0, 0x80000000, len(table)//8,
                      0xc0017600, 12, second_source >> 8, *rebind,
                      *set_base(1), 0xc0012d00, counts[1], 2, *late])
    if image is None:
        image = bytes([240, 128, 64, 255])*4096
    if attachment is None:
        attachment = bytes([16, 64, 160, 255])*4096
    if table_in_target:
        attachment = table + attachment[len(table):]
    resources = [(0x1000, cx), (0x2000, pack(0x242, 4)), *base_tables,
                 (0x3000, table),
                 (texture, image),
                 (first - vertex_prefix, payload[:vertex_prefix] + attachment)]
    if second_image is not None:
        resources.append((second, second_image))
    vs = (0x8000, pack(0x01030000, 0x01030100, 0x01030001))
    if vertex is not None:
        vs = (vertex_shader, vertex)
        if views is None:
            resources.append((vertex_buffer - 16, bytes(16) + payload))
        else:
            resources.append((vertex_buffer, payload))
    data = bytearray(struct.pack("<4s4IQI", b"PS5S", 1, origin, 2, serial, 0x4000, len(resources)))
    for address, body in [(commands, pack(*words)), vs, (shader, pixel)]:
        data += struct.pack("<QI", address, len(body)//4) + body
    for address, body in resources:
        data += struct.pack("<QI", address, len(body)) + body
    return data + pack(zlib.crc32(data))


def run(path, error=None, **args):
    path.write_bytes(capture(**args))
    result = subprocess.run([sys.argv[1], path, "--rdna-pixel"], capture_output=True, timeout=15)
    if error:
        if result.returncode != 1 or result.stdout or error not in result.stderr:
            # Keep failed captures with large byte arrays out of diagnostics.
            options = {k: v for k, v in args.items() if not isinstance(v, (bytes, bytearray))}
            raise RuntimeError((options, error, result.returncode, len(result.stdout), result.stderr))
    elif result.returncode == 77:
        sys.exit(77)
    elif result.returncode or len(result.stdout) != 16384:
        raise RuntimeError(("missing RGBA8 target", result.stderr))
    return result.stdout


def following_vertices(right_u=64):
    # Two vertical halves. Reverse the sampler's horizontal coordinate so
    # selecting the original four quads cannot reproduce the expected image.
    data = bytearray()
    for left, u in ((-1, 192), (0, right_u)):
        for x, y in ((0,1), (1,1), (0,-1), (1,1), (1,-1), (0,-1)):
            data += struct.pack("<4f4B", left+x, y, 0, 1, u, 128, 0, 255)
            data += bytes([0xbc])*12
    return data


def test_vertex_base(path, stream, row, frame_header, six):
    tail = following_vertices()
    payload = quadrants() + tail
    options = dict(stream, counts=(24, 12), bases=(0, 24), payload=payload)
    pixels = run(path, **options)
    expected = (row[128:] + row[:128])*64
    if pixels != expected or run(path, **options, frame_prefix=frame_header) != expected:
        raise RuntimeError("base 24 did not select the two following quads")

    changed = dict(options, payload=quadrants() + following_vertices(right_u=192))
    if run(path, **changed) != row[128:]*128:
        raise RuntimeError("last six vertices did not control the right half")

    # UC state survives the first draw. Only the selected twelve records
    # are needed in this capture, even on the first draw.
    capacity = 76800
    sparse = dict(options, counts=(12, 12), bases=(24, None), payload=tail,
                  views=descriptors(vertex_buffer-24*32, capacity=capacity))
    standalone = run(path, **dict(sparse, counts=(12,), sync=False))
    left = bytes((120, 64, 32, 255))*32
    right = bytes((16, 64, 160, 255))*32
    if standalone != (left + right)*64:
        raise RuntimeError("standalone draw lost selected vertices or scissor")
    if run(path, **sparse) != expected:
        raise RuntimeError("inherited base required inactive stream bytes")
    run(path, b"missing_range", **dict(sparse, payload=tail[:-1]))

    # Resetting the base makes the original four quads active again.
    restored = dict(options, counts=(12, 24), bases=(24, 0))
    if run(path, **restored) != row*64:
        raise RuntimeError("base reset did not select the start of the stream")
    run(path, b"unsupported_draw", **dict(restored, bases=(24, None)))

    # A target starting in the final unused twelve bytes is legal. Moving
    # it one dword earlier would clobber the last normalized color.
    def adjacent(prefix):
        return dict(sparse, payload=payload, vertex_prefix=prefix,
                    views=descriptors(first-prefix, capacity=capacity))
    if run(path, **adjacent(36*32-12)) != expected:
        raise RuntimeError("tail padding participated in reads")
    run(path, b"vertex_target_alias", **adjacent(36*32-16))
    for base in (None, 0, 23, 25, 76800, 0xffffffff):
        run(path, b"unsupported_draw", **dict(options, bases=(0, base)))
    for count in (3, 6, 24):
        run(path, b"unsupported_draw", **dict(options, counts=(24, count)))
    run(path, b"invalid_vertex_shape", **dict(sparse, views=descriptors(vertex_buffer)))
    run(path, b"unsupported_register", **dict(six, counts=(6, 12), bases=(None, 24)))
    run(path, b"unsupported_register", counts=(3, 12), bases=(None, 24))
    return options, pixels


def gradient(x, y):
    # R and G identify both sampled coordinates independently. Even RGB
    # values keep the fragment shader's half-gain conversion exact.
    return (4*x, 4*y, 2*(x+y), 255)


def shade(x, y):
    r, g, b, a = gradient(x, y)
    return bytes((r//2, g//2, b//2, a))


def verify_rebound_pixels(data, old_uv, record, written_uv):
    # All six records start with the same UV. Only the second triangle
    # contains the selected record. Clip W is constant, so UV interpolation
    # uses ordinary screen-space barycentric weights at pixel centers.
    checked = [0, 0]
    changed = 0
    stale = shade(*(64*c//255 for c in old_uv))
    for y in range(3, 61):
        for x in range(3, 61):
            if abs(x + y + 1 - 64) < 3:
                continue  # stay away from the common edge and outer borders
            lower = x + y + 1 > 64
            weight = 0
            if lower:
                # The lower-right triangle is ordered TR, BR, BL.
                # Weights have denominator 128 (twice the image width).
                if record == 3:
                    weight = 127 - 2*y
                elif record == 5:
                    weight = 127 - 2*x
            # UNORM8 divides by 255. Multiplying by 64 texels cancels
            # half the weight denominator. Ignore nearest-filter ties.
            coords = [divmod((128-weight)*a + weight*b, 510)
                      for a, b in zip(old_uv, written_uv)]
            if any(min(rem, 510-rem) < 16 for _, rem in coords):
                continue
            expected = shade(coords[0][0], coords[1][0])
            offset = (64*y+x)*4
            actual = data[offset:offset+4]
            if actual != expected:
                raise RuntimeError(("rebound vertex UV", record, x, y, actual, expected))
            checked[int(lower)] += 1
            changed += expected != stale
    if min(checked) < 1000:
        raise RuntimeError(("insufficient interior samples", checked))
    if (record is None and changed) or (record is not None and changed < 1000):
        raise RuntimeError(("vertex dependency was not observable", record, changed))


def test_single_level_samplers(path):
    # Both draws sample the same untouched 64x64 texture. Rebind only S#
    # before the second draw, which covers every pixel of the final target.
    image = b"".join(bytes(gradient(x, y)) for y in range(64) for x in range(64))
    standard = (0x92, 0, 0, 0)
    ranged = (0x92, 0x00fff000, 0x05000000, 0)

    def sample(sampler, payload, error=None):
        return run(path, error, image=image, second_source=texture,
                   vertex=vertex_program, counts=(6, 6), records=6, payload=payload,
                   rebind=(0xc0047600, 0x14, *sampler))

    # Derivatives are two texels per pixel for minification and half a
    # texel per pixel for magnification. Keep pixel centers off texel ties.
    # The first case spans both borders, exercising clamp on X and Y.
    for scale, origin in ((2, -31.5), (0.5, 16)):
        payload = bytearray(vertices(rectangle=True))
        for i in range(6):
            offset = 24*i + 8
            u, v = struct.unpack_from("<2f", payload, offset)
            struct.pack_into("<2f", payload, offset,
                             origin/64 + u*scale, origin/64 + v*scale)
        coords = [min(63, max(0, int(origin + (p + 0.5)*scale))) for p in range(64)]
        expected = b"".join(shade(x, y) for y in coords for x in coords)
        reference = sample(standard, payload)
        if reference != expected or sample(ranged, payload) != reference:
            raise RuntimeError(("nearest clamp mismatch", scale))

    # The ranged sampler cannot authorize an absent, tiled or mipmapped
    # texture. Rebind all eight T# words and all four S# words together.
    missing = (0,)*8
    tiled = (texture >> 8, 0xc3800000, 0x800fc00f, 0x90100fac, 0, 0, 0, 0)
    mipmapped = (texture >> 8, 0xc3800000, 0x800fc00f, 0x90010fac, 0, 0, 0, 0)
    for descriptor in (missing, tiled, mipmapped):
        run(path, b"unsupported_image", image=image, second_source=texture,
            rebind=(0xc00c7600, 0x0c, *descriptor, *ranged))

    # Reject the whole replay on an invalid second sampler.
    for index, bit in ((0, 0), (1, 0), (2, 20), (2, 22), (2, 26)):
        unsupported = list(ranged)
        unsupported[index] ^= 1 << bit
        sample(unsupported, vertices(rectangle=True), b"unsupported_sampler")


def test_attribute_rebind(path, typed):
    image = b"".join(bytes(gradient(x, y)) for y in range(64) for x in range(64))
    old_uv = (200, 180)
    records = attributes()
    for i in range(6):
        records[32*i+16:32*i+18] = bytes(old_uv)

    # Place the consumer's two typed views inside the first attachment.
    # Pass one samples the gradient with the original full-screen UVs.
    # Its one-pixel scissor writes precisely one normalized RGBA field,
    # leaving the float4 positions and all other vertex fields intact.
    row = 12
    offset = row * 64 * 4
    target = bytearray(64*64*4)
    target[offset:offset+len(records)] = records
    options = dict(typed, image=image, attachment=target, second_source=texture,
                   rebind=(0xc0087600, 0x4c, *descriptors(first + offset)))

    # Moving the write into the last record's padding is a stale-data
    # control. Pass two must sample the original UV across both triangles.
    padding = run(path, **options, write_pixel=(45, row))
    verify_rebound_pixels(padding, old_uv, None, old_uv)

    for record in (3, 5):
        x = (32*record + 16)//4
        updated = run(path, **options, write_pixel=(x, row))
        verify_rebound_pixels(updated, old_uv, record, shade(x, row)[:2])
        # Both draws sample the same read-only gradient. Only the new
        # vertex binding can cause this missing-acquire failure.
        run(path, b"missing_acquire", **options, write_pixel=(x, row), sync=False)


def test_submission_chain(root, six, rectangle):
    # The producer writes the second attachment. A separate command buffer
    # samples it into the left half of the first, with no copy in its PS5S.
    chain = root / "chain"
    chain.mkdir()
    consumer = dict(six, counts=(6,), sync=False, source=second)
    (chain / "2.ps5s").write_bytes(capture(**consumer, serial=2, second_image=None))

    def replay(output):
        return subprocess.run([sys.argv[1], chain, "--render", "--output", output],
                              capture_output=True, timeout=30)

    missing = root / "missing"
    failed = replay(missing)
    if failed.returncode != 1 or b"missing_range" not in failed.stdout or list(missing.glob("*.png")):
        raise RuntimeError(("consumer ran without a producer", failed))

    (chain / "1.ps5s").write_bytes(capture(**six))
    # Fresh CPU bytes must override the previous writer at the same address.
    (chain / "3.ps5s").write_bytes(capture(**consumer, serial=3,
                                         second_image=bytes((80, 24, 120, 255))*4096))
    frames = root / "frames"
    result = replay(frames)
    if result.returncode or len(list(frames.glob("*.png"))) != 3:
        raise RuntimeError(("submission chain failed", result))

    # Offline PNGs contain one IDAT with unfiltered RGBA8 rows.
    untouched = bytes((16, 64, 160, 255))*32
    for index, expected in enumerate((rectangle,
            (bytes((30, 16, 8, 255))*32 + untouched)*64,
            (bytes((40, 12, 60, 255))*32 + untouched)*64), 1):
        png = (frames / f"frame-{index}.png").read_bytes()
        rows = b"".join(b"\0" + expected[i:i+256] for i in range(0, len(expected), 256))
        if png[37:41] != b"IDAT" or zlib.decompress(png[41:]) != rows:
            raise RuntimeError(("unexpected submission pixels", index))


def test_publications(executable):
    # The first pass halves the left half only. The second samples either
    # that acquired version or the original texture with identical programs.
    options = dict(vertex=vertex_program, counts=(6, 6), records=6,
                   payload=vertices(rectangle=True))
    producer = (bytes((120, 64, 32, 255))*32 + bytes((16, 64, 160, 255))*32)*64
    consumer = (bytes((60, 32, 16, 255))*32 + bytes((8, 32, 80, 255))*32)*64

    def check(expected, error=None, **changes):
        result = subprocess.run([executable], input=capture(**options, **changes),
                                capture_output=True, timeout=10)
        if result.returncode == 77 and not error:
            sys.exit(77)
        if result.returncode != int(bool(error)) or result.stdout != expected or (
                error and result.stderr.strip() != error):
            raise RuntimeError(("pixel publications", changes, result.returncode,
                                len(result.stdout), result.stderr))

    # A late invalid sampler or stage entry must fail before the first write.
    check(b"", b"missing_register", views=[])
    check(b"", b"unsupported_sampler", rebind=(0xc0017600, 0x14, 0))
    check(b"", b"invalid_vertex_entry", rebind=(0xc0017600, 0x48, 0))
    for source, pixels in ((first, consumer), (texture, bytes((120, 64, 32, 255))*4096)):
        expected = struct.pack("<Q", first) + producer + (struct.pack("<Q", second) + pixels)*2
        check(expected, second_source=source)


if sys.argv[1] == "--publications":
    test_publications(sys.argv[2])
    sys.exit(0)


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
    test_single_level_samplers(path)
    run(path, b"texture_target_alias", source=first)
    run(path, b"invalid_pixel_entry", entry=shader+256)
    run(path, b"missing_pixel_end", pixel=program[:-4]+pack(0))
    run(path, b"unsupported_operation", late=(0xc000ff00, 0))
    pair = run(path, vertex=vertex_program)
    if pair != data or pair != run(path, vertex=vertex_program):
        raise RuntimeError("vertex program output differs from control or repeat")
    # The later CX table was decoded before the first draw overwrote its bytes.
    run(path, b"table_dependency", vertex=vertex_program, table_in_target=True)
    # An unused fourth record or the padding of the third can overlap MRT0.
    for prefix in (72, 64):
        if run(path, vertex=vertex_program, buffer=first-prefix,
               records=4, vertex_prefix=prefix) != pair:
            raise RuntimeError("unused vertex bytes changed the draw")
    run(path, b"vertex_target_alias", vertex=vertex_program, buffer=first-60,
        records=4, vertex_prefix=60)
    # One DRAW_INDEX_AUTO per pass covers the full target with two triangles.
    # The first scissor restricts its writes to the left 32 columns. The
    # second pass samples both halves, including every shared-edge pixel.
    six = dict(vertex=vertex_program, counts=(6, 6), records=6,
               payload=vertices(rectangle=True))
    rectangle = run(path, **six)
    row = bytes((60, 32, 16, 255))*32 + bytes((8, 32, 80, 255))*32
    if rectangle != row*64:
        raise RuntimeError("incomplete six-vertex rectangle")
    test_submission_chain(path.parent, six, rectangle)
    # With WINDOW_OFFSET_DISABLE clear, an explicit zero offset lets
    # the scissor select the left half. Alpha MAX preserves 192 on the
    # even columns and replaces 64 by 128 on the odd columns.
    old = bytes((20, 40, 60, 192, 20, 40, 60, 64))
    transparent = dict(six, counts=(6,), sync=False, attachment=old*2048,
                       image=bytes((220, 40, 60, 128))*4096)
    window = (0x94, 0, 0x80, 0, 0x1e0)
    maximum = run(path, extra_context=(*window, 0x61610504), **transparent)
    if maximum != (bytes((65, 30, 45, 192, 65, 30, 45, 128))*16 + old*16)*64:
        raise RuntimeError("wrong RGB or MAX alpha")
    disabled = run(path, extra_context=(*window, 0x21010101), **transparent)
    if disabled != (bytes((110, 20, 30, 128))*32 + old*16)*64:
        raise RuntimeError("disabled blend modified fragment output")
    run(path, b"unknown_window_offset", extra_context=(0x94, 0), **transparent)
    run(path, b"unsupported_window_offset", extra_context=(0x94, 0, 0x80, 1), **transparent)
    # The recorded flip does not present anything. The two draws retain the
    # same target bytes despite the relocated scratch synchronization.
    frame_header = (0xc0001200, 9, 0xc004105c, 1, 0, 1, 0, 0)
    if run(path, frame_prefix=frame_header, **six) != rectangle:
        raise RuntimeError("frame prefix changed six-vertex replay")
    run(path, b"unsupported_frame_flip", frame_prefix=frame_header[:-1]+(1,), **six)
    run(path, b"unsupported_sync", frame_prefix=frame_header, corrupted=True, **six)
    # A later three-vertex draw must ignore the other three records.
    mixed = run(path, **dict(six, counts=(6, 3)))
    if mixed[:4] != row[:4] or mixed[-4:] != bytes((4, 8, 12, 255)):
        raise RuntimeError("stale vertex count")
    # Sixth record ends at byte 136. An unused seventh record and final
    # padding can alias the target, but even one fetched dword cannot.
    for prefix in (144, 136):
        if run(path, **dict(six, buffer=first-prefix, records=7, vertex_prefix=prefix)) != rectangle:
            raise RuntimeError("inactive vertex bytes changed the rectangle")
    run(path, b"vertex_target_alias", **dict(six, buffer=first-132, vertex_prefix=132))
    run(path, b"buffer_bounds", **dict(six, records=5))
    # The entire declared view still has to fit the captured allocation.
    run(path, b"missing_range", **dict(six, records=7))
    run(path, b"missing_range", **dict(six, payload=six["payload"][:-1]))
    run(path, b"unsupported_draw", counts=(3, 6))
    run(path, b"unsupported_draw", **dict(six, counts=(6, 5)))
    narrow = run(path, vertex=vertex_program, payload=vertices(right=0))
    if narrow[4*20:4*21] != bytes([8, 32, 80, 255]) or narrow[4*40:4*41] != bytes([4, 8, 12, 255]):
        raise RuntimeError("vertex positions did not resize the triangle")
    fixed = run(path, vertex=vertex_program, payload=vertices(fixed_uv=True))
    if fixed[:4] != bytes([8, 32, 80, 255]):
        raise RuntimeError("constant UV did not sample the right half")
    run(path, b"unsupported_register", late=(0xc0017600, 0x48, 1))
    run(path, b"generated_only", vertex=vertex_program, origin=2)
    run(path, b"invalid_vertex_entry", vertex=vertex_program, vs_entry=vertex_shader+256)
    run(path, b"unsupported_vertex_layout", vertex=vertex_program, vs_layout=6)
    run(path, b"unsupported_vertex_stride", vertex=vertex_program, stride=12)
    run(path, b"buffer_bounds", vertex=vertex_program, records=2)
    run(path, b"missing_range", vertex=vertex_program, payload=vertices()[:-1])
    run(path, b"vertex_target_alias", vertex=vertex_program, buffer=first)
    run(path, b"unsupported_vertex_load", vertex=pack(0)+vertex_program[4:])
    # Only the vertex input depends on draw A. The second texture is read-only.
    run(path, b"missing_acquire", vertex=vertex_program, sync=False, second_source=texture,
        rebind=(0xc0027600, 0x4c, first, 24 << 16))
    # Compare the same two passes with typed XYZW + RGBA and raw XYUV.
    typed = dict(vertex=attribute_program, counts=(6, 6), vs_rsrc1=2, vs_layout=16,
                 views=descriptors(vertex_buffer), payload=attributes())
    test_attribute_rebind(path, typed)
    rendered = run(path, **typed)
    if run(path, frame_prefix=frame_header, **typed) != rendered:
        raise RuntimeError("frame prefix changed typed vertex replay")
    if rendered != rectangle or rendered != run(path, **typed):
        raise RuntimeError("interleaved attributes differ from rectangle or repeat")
    # Changing W alone must shrink the rectangle to the center 32x32.
    smaller = run(path, **dict(typed, payload=attributes(w=4)))
    for y in range(64):
        for x in range(64):
            start = 4*(64*y+x)
            covered = smaller[start:start+4] != bytes((4, 8, 12, 255))
            if covered != (16 <= x < 48 and 16 <= y < 48):
                raise RuntimeError(("ignored clip W", x, y))
    ba = attribute_program[:32] + pack(0x00000807) + attribute_program[36:]
    if run(path, **dict(typed, vertex=ba)) != (row[128:] + row[:128])*64:
        raise RuntimeError("wrong normalized attribute channels")

    run(path, b"generated_only", **dict(typed, origin=2))
    run(path, b"unsupported_draw", **dict(typed, counts=(6, 3)))
    run(path, b"unsupported_vertex_layout", **dict(typed, vs_rsrc1=1))
    run(path, b"unsupported_vertex_layout", **dict(typed, vs_layout=8))
    run(path, b"missing_range", **dict(typed, payload=attributes()[:-1]))
    run(path, b"missing_register", **dict(typed, views=typed["views"][:-1]))
    # A second-pass write to just the color descriptor is still validated.
    run(path, b"invalid_vertex_shape", **dict(typed, rebind=(0xc0017600, 0x52, 5)))
    for controls in [(0x01014fac, 0x38fac), (0x4dfac, 0x4dfac)]:
        run(path, b"unsupported_vertex_control", **dict(typed, views=descriptors(vertex_buffer, *controls)))
    run(path, b"unsupported_register", **dict(six, late=(0xc0017600, 0x50, 0)))
    run(path, b"unsupported_register", **dict(typed, late=(0xc0017600, 0x54, 0)))
    # A target may start in the 12 unused bytes after record six. Moving
    # it one dword earlier would alias only the last normalized attribute.
    padding = dict(typed, vertex_prefix=180, views=descriptors(first-180))
    if run(path, **padding) != rectangle:
        raise RuntimeError("inactive attribute padding participated in the draw")
    run(path, b"vertex_target_alias", **dict(typed, vertex_prefix=176, views=descriptors(first-176)))
    # Isolate the vertex dependency. Only the last RGBA dword of pass two
    # comes from the first target and the texture is read-only.
    run(path, b"missing_acquire", **dict(typed, sync=False, second_source=texture,
        vertex_prefix=176, rebind=(0xc0087600, 0x4c, *descriptors(first-176))))

    # The advertised capacity excludes page rounding. Only the active
    # records are captured, even though the two descriptors cover a stream.
    capacity = 300 * 8192 // 32
    stream = dict(typed, counts=(24, 24), payload=quadrants(),
                  views=descriptors(vertex_buffer, capacity=capacity))
    following, offset_pixels = test_vertex_base(path, stream, row, frame_header, six)
    streamed = run(path, **stream)
    if streamed != rectangle:
        raise RuntimeError("24 vertices did not cover all four quadrants")
    # The next draw replaces both descriptors and keeps the same shader.
    switched = dict(typed, counts=(6, 24), payload=attributes()+quadrants(),
                    rebind=(0xc0087600, 0x4c, *descriptors(vertex_buffer+192, capacity=capacity)))
    if run(path, **switched) != rectangle:
        raise RuntimeError("six-to-streamed descriptor transition changed pixels")
    redirected = run(path, **dict(stream, payload=quadrants(True)))
    if redirected != row*32 + row[:128]*64:
        raise RuntimeError("wrong UVs in last streamed quad")
    run(path, b"unsupported_draw", counts=(24, 24))
    run(path, b"unsupported_draw", **dict(six, counts=(24, 24), records=24, payload=six["payload"]*4))
    run(path, b"unsupported_draw", **dict(stream, counts=(24, 25)))
    run(path, b"unsupported_draw", **dict(stream, counts=(24, capacity)))
    run(path, b"missing_range", **dict(stream, payload=quadrants()[:-1]))
    run(path, b"invalid_vertex_shape", **dict(stream, counts=(24, 6)))
    for wrong in (6, 24, capacity-1, 38*65536//32):
        run(path, b"invalid_vertex_shape", **dict(stream, views=descriptors(vertex_buffer, capacity=wrong)))
    run(path, b"invalid_vertex_shape", **dict(stream, rebind=(0xc0017600, 0x52, 24)))
    run(path, b"unsupported_vertex_control", **dict(stream,
        views=descriptors(vertex_buffer, color=0x38fad, capacity=capacity)))
    # The last twelve bytes belong to the stride but no instruction loads them.
    def adjacent(prefix):
        return dict(stream, vertex_prefix=prefix, views=descriptors(first-prefix, capacity=capacity))
    if run(path, **adjacent(756)) != rectangle:
        raise RuntimeError("stream padding affected the draw")
    run(path, b"vertex_target_alias", **adjacent(752))

    if len(sys.argv) >= 4:
        output = Path(sys.argv[3])
        output.mkdir(exist_ok=True)
        (output / "pixel.ps5s").write_bytes(capture())
        (output / "pixel.rgba").write_bytes(data)
        (output / "pair.ps5s").write_bytes(capture(vertex=vertex_program))
        (output / "pair.rgba").write_bytes(pair)
        (output / "rectangle.ps5s").write_bytes(capture(**six))
        (output / "rectangle.rgba").write_bytes(rectangle)
        (output / "attributes.ps5s").write_bytes(capture(**typed))
        (output / "attributes.rgba").write_bytes(rendered)
        (output / "frame.ps5s").write_bytes(capture(frame_prefix=frame_header, **typed))
        (output / "streamed.ps5s").write_bytes(capture(**stream))
        (output / "streamed.rgba").write_bytes(streamed)
        (output / "following.ps5s").write_bytes(capture(**following))
        (output / "following.rgba").write_bytes(offset_pixels)
