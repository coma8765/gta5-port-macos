"""Exercise loader metadata through the shared static discovery worklist."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from arm_prebuild import read_seeds
from arm_static import discover
from native_text import DATA, RX, elf, self_image

# Same RX and RW layout as native_text.elf, with a larger dynamic table.
# Entry UD2, then sparse MOV/RET and XOR/RET. MOV embeds an interior RET.
SPARSE = bytes.fromhex("cc 0f 0b cc cc cc cc cc b8 c3 00 00 00 c3 cc cc 31 c0 c3")
SLOT = DATA + 0x800


def seed_elf(*, kind=3, symbols=(), relocations=(), init=None):
    """symbols are (info, section, value, size), relocations (slot, info, addend)."""
    image = bytearray(elf(kind=kind, relocations=()))
    image[512:512 + len(SPARSE)] = SPARSE
    struct.pack_into("<Q", image, 64 + 32, len(SPARSE))
    data = bytearray(256)
    tags = []

    def append(blob):
        address = DATA + len(data)
        data.extend(blob)
        return address

    if init is not None:
        tags.append((12, init))
    if relocations:
        table = b"".join(struct.pack("<QQq", *row) for row in relocations)
        tags.extend(((7, append(table)), (8, len(table)), (9, 24)))
    if symbols:
        # One SysV hash bucket and one chain element per dynamic symbol.
        count = len(symbols) + 1
        words = [1, count, 1, 0, *range(2, count), 0]
        tags.append((4, append(struct.pack(f"<{len(words)}I", *words))))
        data.extend(bytes(-len(data) % 8))
        names, table = bytearray(1), bytearray(24)
        for i, (info, section, value, size) in enumerate(symbols):
            table.extend(struct.pack("<IBBHQQ", len(names), info, 0, section, value, size))
            names.extend(f"sym{i}\0".encode())
        tags.extend(((6, append(table)), (11, 24), (5, append(names)), (10, len(names))))
    for i, tag in enumerate(tags):
        struct.pack_into("<QQ", data, i * 16, *tag)
    assert len(data) <= SLOT - DATA
    image[768:] = data
    struct.pack_into("<Q", image, 64 + 56 + 32, len(data))
    dynamic_size = 16 * (len(tags) + 1)
    struct.pack_into("<QQ", image, 64 + 112 + 32, dynamic_size, dynamic_size)
    return bytes(image)


def indexed_elf():
    # One read-only load, with a v1 zR CIE and an FDE for the sparse MOV.
    image = bytearray(seed_elf())
    va = DATA + 4096
    struct.pack_into("<H", image, 56, 5)
    for i, (kind, size) in enumerate(((1, 68), (0x6474e550, 20)), 3):
        struct.pack_into("<IIQQQQQQ", image, 64 + i*56, kind, 4, 1024, va, 0, size, size, 1)
    image.extend(struct.pack("<IIIii", 0x3b031b01, 16, 1, RX + 8 - va, 44))
    image.extend(struct.pack("<II", 20, 0) + bytes.fromhex("01 7a 52 00 01 78 10 01 1b") + bytes(7))
    image.extend(struct.pack("<IIiII", 16, 28, RX + 8 - (va + 52), 6, 0) + bytes(4))
    return image


def preceding_elf(**metadata):
    # Two FDEs before the header, unrelated bytes after its counted index.
    image = bytearray(seed_elf(**metadata))
    va = DATA + 4096
    struct.pack_into("<H", image, 56, 5)
    for i, (kind, off, size) in enumerate(((1, 0, 113), (0x6474e550, 68, 45)), 3):
        struct.pack_into("<IIQQQQQQ", image, 64 + i*56, kind, 4, len(image) + off,
                         va + off, 0, size, size, 1)
    image.extend(struct.pack("<II", 20, 0) + bytes.fromhex("01 7a 52 00 01 78 10 01 1b") + bytes(7))
    image.extend(struct.pack("<IIiII", 16, 28, RX + 8 - (va + 32), 6, 0))
    image.extend(struct.pack("<IIiII", 16, 48, RX + 16 - (va + 52), 3, 0) + bytes(4))
    image.extend(struct.pack("<IiIiiii", 0x3b031b01, -72, 2, RX + 8 - (va + 68), -44,
                             RX + 16 - (va + 68), -24))
    return image + b"X" * 17


def limit_elf(count, base):
    # A duplicate initializer pushes provenance rows one past the real limit.
    image = bytearray(seed_elf())
    size = 256 + 24 * count
    struct.pack_into("<QQ", image, 64 + 56 + 32, size, size + 8 * count)
    struct.pack_into("<QQ", image, 64 + 112 + 32, 80, 80)
    struct.pack_into("<8Q", image, 768, 12, base, 7, DATA + 256, 8, 24 * count, 9, 24)
    for i in range(count):
        image.extend(struct.pack("<QQQ", DATA + size + 8*i, 8, base + i))
    struct.pack_into("<Q", image, 24, base + 1)
    struct.pack_into("<5Q", image, 64 + 8, len(image), base, 0, count + 1, count + 1)
    image.extend(b"\xcc" * (count + 1))
    return image


def check(tool, root):
    (root / "sce_sys").mkdir()
    (root / "sce_sys/param.json").write_text("{}")
    rx, metadata = root / "rx", root / "metadata"

    def extract(image, error=None, *, raw=False, frames=None):
        (root / "eboot.bin").write_bytes(image)
        proc = subprocess.run([tool, root, rx, "--seeds", metadata], capture_output=True, text=True)
        if error:
            assert proc.returncode == 1 and error in proc.stderr and not rx.exists()
            return
        assert not proc.returncode, proc.stderr
        assert not metadata.stat().st_mode & 0o077
        if raw:
            data = metadata.read_bytes()
            rx.unlink()
            metadata.unlink()
            return data
        seeds, report = read_seeds(metadata, frames=frames)
        base, entry = map(int, proc.stdout.split())
        rows = discover(rx.read_bytes(), base, entry, seeds=seeds)
        rx.unlink()
        metadata.unlink()
        return seeds, report, {r["pc"] - base: r["sources"] for r in rows}

    # Packed source labels retain their identity in both old and new snapshots.
    for suffix, expected in [("", []), (" 6", [(8, 14)])]:
        metadata.write_text(f"elf unwind-index\n8 relative+unwind{suffix}\n")
        frames = []
        assert read_seeds(metadata, frames=frames)[0] == [(8, "relative+unwind")]
        assert frames == expected
        metadata.unlink()
    frames = []
    assert extract(seed_elf(), frames=frames)[0] == [] and not frames
    seeds, report, _ = extract(self_image())
    assert report["format"] == "self" and seeds == [(0, "relative")]
    symbols = [(0x12, 1, RX + 8, 6), (2, 1, RX + 8, 0), (0x22, 1, RX + 16, 3)]
    records = [(SLOT, 8, RX + 8), (SLOT + 8, 8, RX + 8), (SLOT + 16, 8, RX + 9),
               (SLOT + 24, 8, DATA), (SLOT + 32, 8, -1), (SLOT + 40, 8, RX + len(SPARSE))]
    for kind in (2, 3, 0xfe10):
        seeds, report, rows = extract(seed_elf(kind=kind, symbols=symbols, relocations=records, init=RX+16))
        assert seeds == [(8, "relative"), (8, "symbol"), (9, "relative"), (16, "init"), (16, "symbol")]
        assert report["starts"] == 3 and report["unwind"] == "no-unwind-header"
        assert set(rows) == {1, 8, 16} and rows[8] == ("relative", "symbol")
    # Same RX with different metadata must give different cache inputs.
    assert extract(seed_elf(relocations=records))[2].keys() == {1, 8}
    assert extract(seed_elf(symbols=symbols))[2].keys() == {1, 8, 16}
    plt = bytearray(seed_elf(relocations=records))
    struct.pack_into("<6Q", plt, 768, 23, DATA + 256, 2, 24 * len(records), 20, 7)
    assert not extract(plt)[0]
    # The loader stores large RELATIVE tables only in its compact vector.
    compact = bytearray(seed_elf())
    count = 65537
    size = 256 + 24 * count
    struct.pack_into("<QQ", compact, 64 + 56 + 32, size, size + 8 * count)
    struct.pack_into("<QQ", compact, 64 + 112 + 32, 64, 64)
    struct.pack_into("<6Q", compact, 768, 7, DATA + 256, 8, 24 * count, 9, 24)
    for i in range(count):
        compact.extend(struct.pack("<QQQ", DATA + size + 8*i, 8, RX + 8))
    assert extract(compact)[0] == [(8, "relative")]
    invalid = [(2, 0, RX, 1), (2, 0xfff1, RX, 1), (1, 1, RX, 1),
               (2, 1, DATA, 1), (2, 1, RX, 2**64-1), (2, 1, RX+len(SPARSE), 0)]
    assert not extract(seed_elf(symbols=invalid))[0]
    bad = bytearray(seed_elf(symbols=symbols))
    struct.pack_into("<Q", bad, 768 + 2*16 + 8, 23)  # malformed DT_SYMENT
    assert not extract(bad)[0]
    duplicate = bytearray(seed_elf(symbols=symbols))
    struct.pack_into("<QQ", duplicate, 768 + 5*16, 11, 24)
    struct.pack_into("<QQ", duplicate, 64 + 112 + 32, 112, 112)
    assert not extract(duplicate)[0]
    frames = []
    seeds, report, rows = extract(indexed_elf(), frames=frames)
    assert seeds == [(8, "unwind")] and report["unwind"] == "unwind-index" and 8 in rows
    assert frames == [(8, 14)]
    for offset, value in [(0, 0), (4, 0xffffffff), (8, 2), (12, 0), (16, 45),
                          (20, 0xffffffff), (32, 0), (44, 12), (48, 27), (52, 0), (56, 12)]:
        broken = indexed_elf()
        struct.pack_into("<I", broken, 1024 + offset, value)
        assert not extract(broken)[0], offset
    trailing = indexed_elf()
    struct.pack_into("<QQ", trailing, 64 + 4*56 + 32, 68, 68)
    assert extract(trailing)[0] == [(8, "unwind")]
    frames = []
    seeds, report, rows = extract(preceding_elf(relocations=records[:2]), frames=frames)
    assert seeds == [(8, "relative"), (8, "unwind"), (16, "unwind")]
    assert report["starts"] == 2 and rows[8] == ("relative", "unwind") and 16 in rows
    assert frames == [(8, 14), (16, 19)]
    # Touching extents are valid. An overlap suppresses all optional bounds,
    # including when the next index entry refers to an unsupported CIE.
    for supported in (True, False):
        image = preceding_elf()
        if not supported:
            # Replace the second FDE with a short CIE and its own FDE.
            struct.pack_into("<5I", image, 1024 + 44, 4, 0, 8, 12, 0)
            struct.pack_into("<i", image, 1024 + 92, 52 - 68)
        for length in (8, 9):
            struct.pack_into("<I", image, 1024 + 36, length)
            frames = []
            seeds, report, _ = extract(image, frames=frames)
            assert report["unwind"] == "unwind-index"
            assert seeds == [(8, "unwind")] + ([(16, "unwind")] if supported else [])
            expected = [(8, 16)] + ([(16, 19)] if supported else [])
            assert frames == (expected if length == 8 else [])
    # Header at 68. Reject underflow, overlap, wrong counts, unordered PCs,
    # duplicate/interior FDE pointers and late mismatches without partial output.
    for offset, value in [(72, -73), (72, -4), (76, 0), (76, 1), (76, 3), (76, 500001),
                          (88, RX + 8 - (DATA + 4096 + 68)), (92, -44), (92, -23),
                          (44, 24), (48, 47), (52, 0), (56, 4), (60, 1)]:
        broken = preceding_elf()
        struct.pack_into("<i", broken, 1024 + offset, value)
        frames = []
        seeds, report, _ = extract(broken, frames=frames)
        assert not seeds and not frames and report["unwind"] == "unwind-unsupported", offset
    for field, value in [(64 + 3*56 + 4, 6), (64 + 4*56 + 8, 1025)]:
        broken = indexed_elf()
        struct.pack_into("<I", broken, field, value)
        assert not extract(broken)[0]
    # The original packing threshold keeps accepted cache inputs byte-identical.
    boundary = limit_elf(500000, 0x2000000)
    data = extract(boundary, raw=True)
    assert data.startswith(b"elf no-unwind-header\n0 init+relative\n1 relative\n")
    assert data.count(b"\n") == 500001 and data.endswith(b"499999 relative\n")
    struct.pack_into("<Q", boundary, 776, 0x2000000 + 500000)
    data = extract(boundary, raw=True)
    assert data.count(b"\n") == 500002 and data.endswith(b"500000 init\n")
    # Inspect the full metadata budget without decoding a million instructions.
    boundary = limit_elf(1000000, 0x2000000)
    data = extract(boundary, raw=True)
    assert data.startswith(b"elf no-unwind-header\n0 init+relative\n1 relative\n")
    assert data.count(b"\n") == 1000001 and data.endswith(b"999999 relative\n")
    struct.pack_into("<Q", boundary, 776, 0x2000000 + 1000000)
    assert extract(boundary, raw=True) == b"elf no-unwind-header\noverflow\n"
    unwind = bytearray(seed_elf())
    struct.pack_into("<H", unwind, 56, 4)
    struct.pack_into("<I", unwind, 64 + 3*56, 0x6474e550)
    seeds, report, _ = extract(unwind)
    assert not seeds and report["unwind"] == "unwind-unsupported"
    extract(seed_elf(relocations=[(RX, 8, RX)]), "invalid_relative")
    extract(seed_elf(relocations=[(SLOT, 8, RX), (SLOT+7, 8, RX)]), "overlapping_relocations")
    metadata.write_bytes(b"keep")
    extract(seed_elf(), "output_create_failed")
    assert metadata.read_bytes() == b"keep"


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        check(sys.argv[1], Path(tmp))
