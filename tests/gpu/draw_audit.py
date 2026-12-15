"""Build generated PS5S dependency graphs without opening a GPU device."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import zlib


def pack(*words):
    return struct.pack(f"<{len(words)}I", *words)


# LLVM 19 synthetic programs in primitive.s, modulation.s, masked.s and fill.s.
vertex = pack(
    0xbfa00003, 0x93ebff03, 0x00080008, 0x8700ff03, 0x000000ff, 0x8f6a8c6b,
    0x887c6a00, 0xbf800000, 0xbf900009, 0x81ea6bc0, 0x90fe6ac1, 0xf8000941,
    0x00000000, 0x81ea00c0, 0xbf8cff0f, 0x90fe6ac1, 0x7e200280, 0xf4040109,
    0xfa000000, 0xbe8603ff, 0x022c0204, 0xbe8703ff, 0x0fac03ac, 0xf4240484,
    0xfa000000, 0xbf800000, 0xf4240206, 0xfa000000, 0x7e2202f2, 0xbf8cc07f,
    0x8f6b8404, 0x93eaff04, 0x0001001a, 0x876bff6b, 0x000001f0, 0xbf066a80,
    0xf4080008, 0xd6000000, 0x858a807e, 0x938eff04, 0x00070007, 0x93eaff04,
    0x00020005, 0x8f0f8c0e, 0x98ebff6a, 0x000c0000, 0xbf8cc07f, 0x876aff03,
    0xfff80000, 0x948c6b06, 0x886a0f6a, 0xd5010000, 0x002a0b08, 0x886a0c6a,
    0x93ebff04, 0x000c000e, 0xbf06800e, 0x7e245412, 0x85036a03, 0x8f6a8405,
    0xe00c2000, 0x6b000000, 0x876aff6a, 0x000001f0, 0x93ebff05, 0x0001001a,
    0xf4080008, 0xd4000000, 0xbf066b80, 0x7e265413, 0x858a807e, 0x9384ff05,
    0x00070007, 0x93ebff05, 0x00020005, 0xbf8cc07f, 0x870cff03, 0xfff80000,
    0x8f6a8c04, 0x98ebff6b, 0x000c0000, 0x880c6a0c, 0x94ea6b06, 0xd5010004,
    0x002a0b08, 0x886a6a0c, 0x93ebff05, 0x000c000e, 0xbf068004, 0x7e280a09,
    0x85036a03, 0x7e2a0a08, 0xe00c2000, 0x6b000404, 0x7e285514, 0x7e2a5515,
    0xbf8c3f71, 0x10002500, 0x10022701, 0x10062903, 0x10042b02, 0xd5410000,
    0x03ce00f4, 0xd5410001, 0x03ca02f5, 0xf80008cf, 0x11100100, 0xbf8c3f70,
    0xf800020f, 0x07060504, 0xf8000213, 0x00000302, 0xbf810000,
)
modulation = pack(
    0xbfa00002, 0xbefc0314, 0xf4240608, 0xfa000000,
    0xf4201a86, 0xfa000570, 0xbe9a047e, 0xbefe0a7e,
    0xc8200100, 0xbf8cc07f, 0x101430f9, 0x868606f4,
    0xc8240000, 0xd541000b, 0x03cc30f4, 0xc8210101,
    0x7e14550a, 0xc8250001, 0xd541000c, 0x01aa1019,
    0x101a1509, 0x06161709, 0x101818f8, 0x201a1a80,
    0xd541800a, 0x23ca170a, 0x7e166b0c, 0x1e1a1b0a,
    0x10141618, 0x3e12150d, 0xf0800f0a, 0x00400409,
    0x00000008, 0xbf8c3f70, 0x5e100b04, 0x5e120f06,
    0xbefe041a, 0xf8001c0f, 0x00000908, 0xbf810000
)
mask = pack(
    0xbfa00002, 0xbefc030c, 0xbe90047e, 0xbefe0a7e,
    0xc8200400, 0xc8240500, 0xc8210401, 0xc8250501,
    0xf0800f08, 0x00400408, 0xbf8c3f70, 0x7c0408f9,
    0x06869280, 0x7c040cf2, 0x7c040af9, 0x068694f2,
    0x87ea126a, 0x87ea6a14, 0x8a906a10, 0xbf840013,
    0xbefe0a10, 0xc8280000, 0xc82c0100, 0xc8300200,
    0xc8340300, 0xc8290001, 0xc82d0101, 0xc8310201,
    0xc8350301, 0x10081504, 0x100a1705, 0x100c1906,
    0x100e1b07, 0x5e100b04, 0x5e120f06, 0xbefe0410,
    0xf8001c0f, 0x00000908, 0xbf810000, 0xbefe0480,
    0xf8001c00, 0x00000000, 0xbf810000
)
fill = pack(0xd7460001, 0x04010c08, 0x7e0c0206, 0x7e080204, 0x7e0e0207,
    0x7e0a0205, 0xe01c2000, 0x80000401, 0xbf810000)


def frame(*, missing=False, corrupt=False, late=None, repeat=False, bad_clear=False, sync=True,
          omit_clear=False, bad_sampler=False, omit_image=False, interleave=None, acquire_next=True,
          release=True, late_release=True, feedback=False, second_width=64):
    cmd = [0xc0001200, 9, 0xc004105c, 1, 0, 1, 0, 0]
    resources = {}

    def shader(base, kind, program):
        reg = (0x20c, 8, 0xc8)[kind]
        h = bytearray((304, 368, 376)[kind])
        address = base + 65536
        n = (240, 400, 800)[kind]
        struct.pack_into("<IIQQ", h, 0, 0x34333231, 0x18, address+96, base)
        struct.pack_into("<Q", h, 32, address+152)
        struct.pack_into("<II", h, 64, len(h), n)
        h[90], h[92] = kind, 2
        h[152:168] = pack(reg, base >> 8, reg+1, 0)
        resources[address] = h
        resources[base] = program.ljust(n, b"\xfd")

    kernel, vs, ps, alt = 0x110000, 0x130000, 0x150000, 0x170000
    source, first, second = 0x220000, 0x260000, 0x2a0000
    shader(kernel, 0, fill)
    shader(vs, 2, vertex)
    shader(ps, 1, modulation)
    shader(alt, 1, (mask[:-4]+pack(0)) if corrupt else mask)

    def clear(dst, count=4096, uniform=True):
        cmd.extend([0xc0037600, 0x207, 64, 1, 1, 0xc0027600, 0x20c, kernel >> 8, 0,
                    0xc0027600, 0x212, 0x402c0041, 0x90,
                    0xc0087600, 0x240, dst, 0x100000, count, 0x4bfac, 1, 1, 1, 1 if uniform else 2,
                    0xc0031500, count, 1, 1, 0x61])

    def table(op, addr, *pairs):
        resources[addr] = pack(*pairs)
        cmd.extend([op, addr, 0, 0x80000000, len(pairs)//2])

    def desc(addr, n=1):
        return [addr, 0x100000, n, 0x4dfac]

    def image(addr):
        return [addr >> 8, 0xc3800000, 0xfc00f, 0x91b00fac, 0, 0x700000, 0, 0]

    def acquire():
        label = (0x10000 + len(cmd)*4 + 16 + 11) & ~7
        cmd.extend([0xc0004600, 0x410, 0xc0004600, 46, 0xc0081000, *([0]*9),
                    0xc0033700, 0x100200, label, 0, 0,
                    0xc0064900, 0x52d, 0x20010000, label, 0, 1, 0, 0,
                    0xc0027904, 0x342, 0xc8010000, label,
                    0xc0053c00, 0x13, label, 0, 1, 0xffffffff, 0x19,
                    0xc0017904, 0x342, 0xc8000000,
                    0xc0065800, 0x80000000, ((label & 255)+287)//256, 0,
                    label >> 8, 0, 0x19, 0x9000,
                    0xc0065800, 0x7fc0, 0xfffffffe, 0xff, 1, 0, 0x19, 0x320])

    if not omit_clear:
        clear(source)
    clear(first)
    clear(second, 2048 if bad_clear else 4096)
    if sync:
        acquire()
    table(0xc0036300, 0x4000, 0xc8, vs >> 8, 0xc9, 0, 8, ps >> 8, 9, 0)
    table(0xc0036400, 0x5000, 0x242, 4)
    table(0xc0039f00, 0x6000, 0x318, first >> 8, 0x390, 0, 0x31b, 0, 0x31c, 0x8028,
          0x31d, 0, 0x31e, 0x48, 0x3b0, (63 << 14) | 63, 0x3b8, 0x4dc6c000,
          0x10f, 0x42000000, 0x110, 0x42000000, 0x111, 0xc2000000, 0x112, 0x42000000,
          0x113, 0x3f800000, 0x114, 0, 0x94, 0 if missing else 0x80000000, 0x95, 0x400040,
          0x8e, 15, 0x8f, 15, 0x1e0, 0, 0x1b6, 1, 0x191, 1)
    cmd.extend([0xc00c7600, 0x8c, *desc(0x8000), *desc(0x8100), 0x8200, 0, 0x8300, 0,
                0xc00c7600 if omit_image else 0xc0147600, 0x14 if omit_image else 0x0c,
                *([] if omit_image else [0]*8 if missing else image(source)),
                0x91 if bad_sampler else 0x92, 0xfff000, 0x5000000, 0, *desc(0x8400, 91), *desc(0x8500),
                0xc0012d00, 6, 2])
    resources[0x8200] = pack(0x9000, 0x200000, 6, 0x4dfac, 0x9010, 0x200000, 6, 0x38fac)
    resources[0x9000] = bytes(192)
    if not missing:
        resources.update({0x8000: pack(0x42800000, 0x42800000), 0x8100: pack(64, 64),
                          0x8300: pack(0, 1), 0x8970: pack(0), 0x8500: pack(0x3e000000, 0)})
    if sync and release:
        acquire()
    if interleave:
        if interleave == "sample":
            clear(first)
        elif interleave == "unrelated":
            clear(0x320000)
        elif interleave == "deferred":
            clear(source)
        elif interleave == "both":
            clear(first)
            clear(second)
        elif interleave == "alias":
            clear(first + 16)
        elif interleave == "bad":
            clear(first, uniform=False)
        else:
            raise ValueError(interleave)
        if acquire_next:
            acquire()
    table(0xc0036300, 0x4100, 8, alt >> 8, 9, 0)
    table(0xc0039f00, 0x6100, 0x318, (first if repeat else second) >> 8,
          0x1b6, 2, 0x191, 0, 0x192, 1, 0x3b0, ((second_width-1) << 14) | 63)
    sample = second if feedback else source if repeat else first
    cmd.extend([0xc0087600, 0x0c, *image(sample), 0xc0012d00, 6, 2])
    if late:
        if late_release:
            acquire()
        if late in ("unrelated", "unrelated_then_sample"):
            clear(0x320000)
        if late is True or late in ("sample", "unrelated_then_sample"):
            clear(first)
        if late in ("target", "bad"):
            clear(second, uniform=late != "bad")
    data = bytearray(struct.pack("<4s4IQI", b"PS5S", 1, 1, 2, 1, 0x4000, len(resources)))
    data += struct.pack("<QI", 0x10000, len(cmd)) + pack(*cmd) + bytes(24)
    for addr, body in resources.items():
        data += struct.pack("<QI", addr, len(body)) + body
    return data + pack(zlib.crc32(data))


def audit(path, error=None, requirements=False, **kwargs):
    path.write_bytes(frame(**kwargs))
    args = [sys.argv[1], "--submission", path]
    if requirements:
        args.append("--requirements")
    result = subprocess.run(args, capture_output=True,
                            text=True, timeout=5)
    if error:
        if result.returncode != 1 or result.stdout or error not in result.stderr:
            raise RuntimeError(result)
        return
    if result.returncode or result.stderr or (not requirements and "0x" in result.stdout):
        raise RuntimeError(result)
    return [dict(field.split("=", 1) for field in line.split()) for line in result.stdout.splitlines()]


with tempfile.TemporaryDirectory() as directory:
    path = Path(directory) / "audit.ps5s"
    one, two, summary = audit(path)
    assert one["vertex_shader"] == one["fragment_shader"] == "ok"
    assert one["color_mask"] == two["color_mask"] == "ok"
    assert one["profile"] == "modulated" and two["profile"] == "masked"
    assert one["image_clear"] == two["target_clear"] == "ok"
    assert two["image_source"] == "prior_target" and two["global_acquires"] == "2"
    assert summary["status"] == "checked" and summary["range_acquires"] == "2"
    assert summary["executed"] == "false" and summary["draws"] == "2"
    one, two, summary = audit(path, missing=True, corrupt=True)
    assert one["image"] == "unbound_zero" and one["raster"] == "unknown_window_offset"
    assert "image_clear" not in one and "image_source" not in one
    assert one["vertices"] == "ok" and one["fragment_shader"] == "ok"
    for key in ("viewport", "dimensions", "selectors", "parameters", "phase"):
        assert one[key] == "missing_range"
    assert two["fragment_shader"] == "missing_mask_end"
    assert summary["status"] == "incomplete"
    assert audit(path, bad_clear=True)[1]["target_clear"] == "tiled_extent"
    assert audit(path, sync=False)[0]["ordering"] == "missing_acquire"
    assert audit(path, sync=False)[1]["image_source"] == "missing_acquire"
    one, two, summary = audit(path, repeat=True)
    assert summary["status"] == "checked"
    assert one["image_version"] == one["target_load_version"] == "1"
    assert one["target_store_version"] == two["target_load_version"] == "2"
    assert two["target_source"] == "prior_target" and two["target_store_version"] == "3"
    assert two["image_source"] == "clear" and two["image_version"] == "1"
    one, two, summary = audit(path, repeat=True, release=False)
    assert summary["status"] == "incomplete" and two["ordering"] == "missing_acquire"
    assert "target_store_version" not in two
    one, two, summary = audit(path, repeat=True, second_width=65)
    assert summary["status"] == "incomplete" and two["target_source"] == "incompatible_surface_view"
    assert "target_store_version" not in two
    assert audit(path, feedback=True)[1]["image_source"] == "surface_feedback"
    assert audit(path, missing=True, bad_sampler=True)[0]["image"] == "unsupported_sampler"
    assert audit(path, omit_image=True)[0]["image"] == "missing_register"
    one, two, summary = audit(path, omit_clear=True)
    assert one["image_clear"] == "missing_clear" and two["fragment_shader"] == "ok"
    assert summary["status"] == "incomplete"
    # A fill inserted between passes replaces the earlier store. Its own
    # acquire must follow it and the first draw cannot see a future version.
    one, two, summary = audit(path, interleave="both")
    assert summary["status"] == "checked" and summary["dispatches"] == "5"
    assert one["target_store_version"] == "2"
    assert two["image_source"] == two["target_source"] == "clear"
    assert two["image_version"] == "3"
    assert two["target_load_version"] == "2" and two["target_store_version"] == "3"
    one, two, summary = audit(path, interleave="unrelated")
    assert summary["status"] == "checked" and two["image_source"] == "prior_target"
    assert two["image_version"] == one["target_store_version"] == "2"
    one, two, summary = audit(path, interleave="sample", repeat=True)
    assert summary["status"] == "checked" and two["target_source"] == "clear"
    assert two["target_load_version"] == "3" and two["target_store_version"] == "4"

    one, two, summary = audit(path, interleave="sample", acquire_next=False)
    assert summary["status"] == "incomplete" and two["ordering"] == "missing_acquire"
    assert "image_version" not in two and "target_store_version" not in two
    one, two, summary = audit(path, interleave="sample", release=False)
    assert summary["status"] == "incomplete" and summary["fills"] == "missing_batch_release"
    assert "target_load_version" not in two and two["vertices"] == "ok"
    one, two, summary = audit(path, omit_clear=True, interleave="deferred")
    assert one["image_clear"] == "missing_clear" and summary["status"] == "incomplete"
    assert "image_version" not in one and "image_version" not in two
    assert audit(path, interleave="alias")[-1]["fills"] == "partial_fill_alias"
    assert audit(path, interleave="bad")[-1]["fills"] == "nonuniform_clear"

    # A trailing clear does not retroactively replace the second draw's
    # consumed or stored version. An unrelated dispatch releases neither.
    for late in ("sample", "target", "unrelated"):
        one, two, summary = audit(path, late=late)
        assert summary["status"] == "checked" and summary["dispatches"] == "4"
        assert two["image_source"] == "prior_target" and two["image_version"] == "2"
        assert two["target_load_version"] == "1" and two["target_store_version"] == "2"
    for late in ("sample", "target", "unrelated_then_sample"):
        one, two, summary = audit(path, late=late, late_release=False)
        assert summary["status"] == "incomplete" and summary["fills"] == "missing_batch_release"
        assert two["target_store_version"] == "2"
    assert audit(path, late="unrelated", late_release=False)[-1]["status"] == "checked"
    assert audit(path, late="bad")[-1]["fills"] == "nonuniform_clear"

    *ranges, one, two, summary = audit(path, requirements=True, missing=True)
    assert summary["ranges"] == "5" and summary["executed"] == "false"
    assert all(r["captured"] == "false" for r in ranges)
    assert one["selectors"] == two["selectors"] and "phase" not in two
    assert one["missing_window_offset"] == two["missing_window_offset"] == "true"
    for key, address in (("selectors", 0x8300), ("viewport", 0x8000), ("dimensions", 0x8100),
                         ("parameters", 0x8500), ("phase", 0x8970)):
        r = ranges[int(one[key])]
        assert int(r["address"], 16) == address and r["bytes"] == ("4" if key == "phase" else "8")
    *ranges, one, two, summary = audit(path, requirements=True)
    assert all(r["captured"] == "true" for r in ranges)
    assert one["missing_window_offset"] == two["missing_window_offset"] == "false"
    audit(path, "missing_mask_end", requirements=True, corrupt=True)
    # Range planning describes only draw inputs. A later overwrite must
    # neither hide earlier dependencies nor imply that their bytes exist.
    for missing in (True, False):
        before = audit(path, requirements=True, missing=missing)
        assert audit(path, requirements=True, missing=missing, late=True) == before
