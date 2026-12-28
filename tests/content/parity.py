"""Pack original A/B in a nested, unmounted D32 → PFSC → exFAT fixture."""
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib

BLOCK = 4096
SECTOR = 512


def checksum(data, bits, skip):
    value = 0
    for i, byte in enumerate(data):
        if i not in skip:
            value = ((value >> 1) + ((value & 1) << (bits - 1)) + byte) % (1 << bits)
    return value


def exfat(folder, reverse, bad, clusters):
    fat_sectors = ((clusters + 2) * 4 + SECTOR - 1) // SECTOR
    heap = 24 + 2 * fat_sectors
    # Exercise the second FAT and its bitmap independently of the first.
    active = int(reverse)
    copies = active + 1
    boot = bytearray(SECTOR * 11)
    boot[:11] = b"\xeb\x76\x90EXFAT   "
    struct.pack_into("<QIIIII", boot, 72, heap + clusters, 24, fat_sectors, heap, clusters, 2)
    struct.pack_into("<HHBBB", boot, 104, 0x100, active, 9, 0, copies)
    boot[510:512] = b"\x55\xaa"
    boot.extend(struct.pack("<I", checksum(boot, 32, {106, 107, 112})) * (SECTOR // 4))
    data = boot * 2 + bytearray((clusters + heap - 24) * SECTOR)
    if bad == "checksum":
        data[23 * SECTOR] ^= 1
    fat = (24 + active * fat_sectors) * SECTOR
    struct.pack_into("<II", data, fat, 0xfffffff8, 0xffffffff)
    next_cluster = 2

    def allocate(count):
        nonlocal next_cluster
        chain = list(range(next_cluster, next_cluster + count))
        next_cluster += count
        if next_cluster > clusters + 2:
            raise ValueError("fixture too large")
        return chain

    def write(chain, payload, linked):
        for i, c in enumerate(chain):
            start = (heap + c - 2) * SECTOR
            data[start:start+SECTOR] = payload[i*SECTOR:(i+1)*SECTOR].ljust(SECTOR, b"\0")
            if linked:
                nxt = chain[i+1] if i+1 < len(chain) else 0xffffffff
                struct.pack_into("<I", data, fat + 4*c, nxt)

    bitmaps = []
    upcase_cluster = []
    param_cluster = None

    def directory(path, root=False):
        nonlocal param_cluster
        children = sorted(path.iterdir(), reverse=reverse)
        if not root and not children:
            return 0, 0
        chain = allocate(2 if root else 1)
        if root:
            bitmaps.extend(allocate(copies))
            upcase_cluster.extend(allocate(1))
        rows = bytearray()
        if root and bad == "duplicate":
            children.append(path/"eboot.bin")
        for item in children:
            isdir = item.is_dir()
            if isdir:
                first, size = directory(item)
                linked = False
            else:
                payload = item.read_bytes()
                size = len(payload)
                blocks = allocate((size + SECTOR - 1) // SECTOR)
                linked = bool(blocks) and (reverse or item.name == "eboot.bin")
                if linked:
                    blocks.reverse()
                write(blocks, payload, linked)
                first = blocks[0] if blocks else 0
            if item.name == "param.json":
                param_cluster = first
                if bad == "bitmap_overlap":
                    first = bitmaps[active]
                if bad == "upcase_overlap":
                    first = upcase_cluster[0]
            name = item.name.encode("utf-16le")
            chunks = [name[i:i+30] for i in range(0, len(name), 30)]
            row = bytearray(64 + 32 * len(chunks))
            struct.pack_into("<BBHH", row, 0, 0x85, 1+len(chunks), 0, 16 if isdir else 0)
            struct.pack_into("<BBxB", row, 32, 0xc0, 1 if linked or not size else 3, len(name)//2)
            struct.pack_into("<Q", row, 40, size)
            struct.pack_into("<IQ", row, 52, first, size)
            for i, chunk in enumerate(chunks):
                struct.pack_into("<Bx30s", row, 64 + 32*i, 0xc1, chunk)
            if item.name == "eboot.bin":
                if bad == "duplicate" and item == children[-1] and rows:
                    row[66] = ord("E")
                if bad == "unicode":
                    row[66:68] = b"\x00\xdc"
                if bad == "size":
                    struct.pack_into("<Q", row, 40, size + 1)
                if bad == "name":
                    row[35] = 0
                if bad == "truncated_name":
                    row[35] = 16
                if bad == "record":
                    row[64] = 0xc0
                if reverse or bad == "critical":
                    row[1] += 1
                    row.extend(struct.pack("<Bx16s14x", 0xc2 if bad == "critical" else 0xe0,
                                           b"synthetic-vendor"))
            struct.pack_into("<H", row, 2, checksum(row, 16, {2, 3}))
            if bad == "directory":
                row[2] ^= 1
            rows.extend(row)
        if root:
            # Place system entries after user files. The active bitmap
            # describes every allocation, including the root and system files.
            table = struct.pack("<130H", *(ord(chr(i).upper()) for i in range(128)),
                                0xffff, 65536 - 128)
            write(upcase_cluster, table, True)
            rows.extend(struct.pack("<B3xI12xIQ", 0x82, checksum(table, 32, set()),
                                    upcase_cluster[0], len(table)))
            bits = bytearray((clusters + 7) // 8)
            for i in range(next_cluster - 2):
                bits[i // 8] |= 1 << (i % 8)
            if bad in ("free", "free_root", "free_bitmap"):
                index = {"free": param_cluster, "free_root": 2,
                         "free_bitmap": bitmaps[active]}[bad] - 2
                bits[index // 8] ^= 1 << (index % 8)
            for identifier, block in enumerate(bitmaps):
                write([block], bits if identifier == active else bytes(len(bits)), True)
                if bad != "missing_bitmap":
                    rows.extend(struct.pack("<BB18xIQ", 0x81, identifier, block,
                                            len(bits) - (bad == "short_bitmap")))
                    if bad == "duplicate_bitmap":
                        rows.extend(rows[-32:])
        if len(rows) > len(chain)*SECTOR:
            raise ValueError("too many test files")
        write(chain, rows, root)
        return chain[0], len(chain) * SECTOR

    directory(folder, True)
    if bad == "cycle":
        struct.pack_into("<I", data, fat + 8, 2)
    return data


def pack(folder, reverse=False, bad=None, *, clusters=96):
    data = exfat(folder, reverse, bad, clusters)
    data.extend(bytes(-len(data) % BLOCK))
    stream = bytearray(BLOCK)
    struct.pack_into("<4sIIIQQQQ", stream, 0, b"PFSC", 0, 6, BLOCK, BLOCK, 64, BLOCK, len(data))
    for i in range(0, len(data), BLOCK):
        struct.pack_into("<Q", stream, 64 + 8*(i//BLOCK), len(stream))
        part = data[i:i+BLOCK]
        if (i//BLOCK) % 2 == reverse:
            zipped = zlib.compress(part)
            if len(zipped) < BLOCK:
                part = zipped
        stream.extend(part)
    struct.pack_into("<Q", stream, 64 + 8*(len(data)//BLOCK), len(stream) - (bad == "terminal"))
    if bad == "codec":
        stream[8] = 99
    if bad == "index":
        stream[72:80] = bytes(8)
    if bad == "inflate":
        stream[BLOCK+4] ^= 1

    start = 8 if reverse else 5
    image = bytearray(start * BLOCK)
    struct.pack_into("<QQ", image, 0, 2, 0x1332a0b)
    struct.pack_into("<I", image, 0x20, BLOCK)
    struct.pack_into("<Q", image, 0x30, 4)
    struct.pack_into("<Q", image, 0x40, 1)
    for index, name in enumerate([b"uroot", b"nested", b"volume.exfat"]):
        struct.pack_into("<IIII", image, (2+index)*BLOCK, index+1, 2 if index == 2 else 3,
                         len(name), 32)
        pos = (2+index)*BLOCK+16
        image[pos:pos+len(name)] = name
    for index, block in enumerate([2, 3, 4, start]):
        inode = BLOCK + 168*index
        size = len(stream) if index == 3 else BLOCK
        struct.pack_into("<Q", image, inode+8, size)
        struct.pack_into("<III", image, inode+96, (size+BLOCK-1)//BLOCK, block, 0xffffffff)
    if bad == "pfs_cycle":
        struct.pack_into("<I", image, 3*BLOCK, 1)
    if bad == "ambiguous":
        struct.pack_into("<IIII12s", image, 4*BLOCK+32, 3, 2, 12, 32, b"second.exfat")
    if reverse:
        # Exchange two physical blocks to exercise the D32 direct pointer list.
        count = (len(stream)+BLOCK-1)//BLOCK
        blocks = list(range(start, start + count))
        blocks[0], blocks[1] = blocks[1], blocks[0]
        if count > 12:
            raise ValueError("too many direct blocks")
        struct.pack_into("<" + "I"*count, image, BLOCK + 168*3 + 100, *blocks)
        stream[:2*BLOCK] = stream[BLOCK:2*BLOCK] + stream[:BLOCK]
    image.extend(stream)
    if bad == "truncated":
        image.pop()
    return image


def run(probe, fixtures, tmp):
    for name in ("A", "B"):
        app = shutil.copytree(fixtures/name, tmp/name)
        (app/"sce_sys"/"12345678901234🌐").write_bytes(bytes(range(256)) * 37)
        (app/"123456789012345").touch()
        (app/"1234567890123456").write_bytes(b"exact")
        (app/"empty").mkdir()
        for reverse in (False, True):
            path = tmp/("unexpected.dat" if reverse else "test.ffpfsc")
            image = pack(app, reverse)
            path.write_bytes(image)
            subprocess.run([probe, path, app], check=True, timeout=10)
            if image != path.read_bytes() or image != pack(app, reverse):
                raise ValueError("guest file operations changed a fixture")
    for bad, reason in {
        "free": "exfat_free_cluster", "free_root": "exfat_free_cluster",
        "free_bitmap": "exfat_free_cluster", "short_bitmap": "exfat_bitmap",
        "bitmap_overlap": "exfat_cycle_or_overlap", "upcase_overlap": "exfat_cycle_or_overlap",
        "missing_bitmap": "missing_exfat_bitmap", "duplicate_bitmap": "exfat_bitmap",
        "critical": "unsupported_exfat_secondary",
        "truncated_name": "exfat_name",
        "pfs_cycle": "pfs_cycle", "ambiguous": "ambiguous_stream",
        "truncated": "image_truncated", "terminal": "pfsc_terminal", "index": "pfsc_index",
        "codec": "unsupported_pfsc_codec", "inflate": "pfsc_inflate",
        "checksum": "exfat_checksum", "cycle": "exfat_cycle_or_overlap",
        "duplicate": "duplicate_name", "size": "exfat_size", "name": "exfat_name",
        "record": "exfat_name", "directory": "exfat_directory", "unicode": "exfat_unicode",
    }.items():
        path.write_bytes(pack(app, bad=bad))
        result = subprocess.run([probe, path, app], capture_output=True, text=True, timeout=10)
        if result.returncode != 1 or result.stderr.strip() != reason:
            raise ValueError((bad, reason, result.returncode, result.stderr))


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as scratch:
        run(sys.argv[1], Path(sys.argv[2]), Path(scratch))
