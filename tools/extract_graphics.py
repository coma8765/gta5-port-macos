"""Extract AGC graphics allocations from a trusted local UE4 PS5 global cache.

Supports the unencrypted v9 package layout observed in Pathless PS5 v2.
Requires liblz4. Keep all generated files outside the repository.
"""
import argparse
import csv
import ctypes
import ctypes.util
import hashlib
from pathlib import Path
import re
import struct


CACHE_NAME = "GlobalShaderCache-SF_PS5.bin".encode("utf-16le")
STAGES = {0: "compute", 1: "pixel", 2: "primitive"}


def read_cache(path):
    """Read the uncompressed entry using the frozen index layout."""
    with path.open("rb") as f:
        size = f.seek(0, 2)
        if size < 230:
            raise ValueError("Truncated package")
        f.seek(-205, 2)
        magic, version, offset, length = struct.unpack("<IIQQ", f.read(24))
        if (magic, version) != (0x5A6F12E1, 9) or offset + length != size - 230:
            raise ValueError("Unsupported package footer")
        if length > 64 << 20:
            raise ValueError("Oversized index")
        f.seek(offset)
        index = f.read(length)
        pos = index.find(CACHE_NAME)
        if pos < 16 or index.count(CACHE_NAME) != 1:
            raise ValueError("Missing or ambiguous cache entry")
        entry, = struct.unpack_from("<I", index, pos - 16)
        record = 112 + entry * 80
        if record + 80 > len(index):
            raise ValueError("Invalid index entry")
        start, stored, raw = struct.unpack_from("<QQQ", index, record)
        if stored != raw or not 0 < raw <= 128 << 20 or start + 53 + raw > offset:
            raise ValueError("Unsupported cache extent")
        f.seek(start)
        header = f.read(53)
        if (struct.unpack_from("<QQI", header, 8) != (stored, raw, 0)
                or header[48] or header[28:48] != index[record + 24:record + 44]):
            raise ValueError("Inconsistent cache header")
        data = f.read(raw)
        if len(data) != raw or hashlib.sha1(data).digest() != header[28:48]:
            raise ValueError("Cache checksum mismatch")
        return data


def lz4_decoder():
    lib = ctypes.CDLL(ctypes.util.find_library("lz4") or "/opt/homebrew/lib/liblz4.dylib")
    decode = lib.LZ4_decompress_safe
    decode.argtypes = (ctypes.c_char_p, ctypes.c_void_p, ctypes.c_int, ctypes.c_int)
    buf = ctypes.create_string_buffer(524288)

    def unpack(data):
        size = decode(data, buf, len(data), len(buf))
        return buf[:size] if size > 0 else b""

    return unpack


def compute_registration(header, code):
    # Match the unrelocated compute entry accepted by shader_analysis/embedded.cpp.
    # A stage byte of zero alone can also occur in uninitialized metadata.
    offset = 32 + struct.unpack_from("<Q", header, 32)[0]
    count = header[92]
    return (not any(header[16:24]) and count >= 2 and offset >= 96 and offset % 4 == 0
            and offset + 8 * count <= len(header)
            and struct.unpack_from("<4I", header, offset) == (0x20c, 0, 0x20d, 0)
            and any(word == 0xbf810000 for word, in struct.iter_unpack("<I", code)))


def records(data, unpack, *, include_compute=False):
    # Candidate scan, not a complete UE archive parser. The AGC signature
    # must occur literally in the compressed stream near the block start.
    seen = set()
    for hit in re.finditer(b"1234", data):
        for pos in range(hit.start(), max(3, hit.start() - 1024), -1):
            n, = struct.unpack_from("<I", data, pos - 4)
            if n > 200000 or pos + n > len(data) or pos + n < hit.end():
                continue
            block = unpack(data[pos:pos + n])
            a = block.find(b"1234\x18\0\0\0")
            if a < 16 or a + 96 > len(block):
                continue
            h, length = struct.unpack_from("<II", block, a + 64)
            if (h < 96 or h % 8 or not length or length % 16 or a + h + length > len(block)
                    or struct.unpack_from("<QQ", block, a - 16) != (h, length)):
                continue
            stage = block[a + 90]
            if stage in STAGES and pos not in seen and (stage != 0 or include_compute):
                header, code = block[a:a + h], block[a + h:a + h + length]
                if stage != 0 or compute_registration(header, code):
                    seen.add(pos)
                    yield stage, pos, header, code
            break


def extract(data, output, unpack):
    output.mkdir(mode=0o700)
    with (output / "graphics-inventory.csv").open("w", newline="") as f:
        writer = csv.writer(f)
        writer.writerow(["stage", "cache_record_offset", "header_bytes",
                         "allocation_bytes", "sha256", "first_endpgm_word"])
        count = 0
        for stage, pos, header, code in records(data, unpack):
            label = STAGES[stage]
            base = output / f"{label}-{pos}"
            base.with_suffix(".header").write_bytes(header)
            base.with_suffix(".bin").write_bytes(code)
            # Diagnostic marker only. Branches can target code beyond it.
            words = struct.unpack(f"<{len(code) // 4}I", code)
            end = words.index(0xBF810000) if 0xBF810000 in words else -1
            writer.writerow([label, pos, len(header), len(code), hashlib.sha256(code).hexdigest(), end])
            count += 1
        if not count:
            raise ValueError("No graphics records recognized")
    return count


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pak", type=Path)
    parser.add_argument("output", type=Path, help="New private output directory")
    args = parser.parse_args()
    try:
        count = extract(read_cache(args.pak), args.output, lz4_decoder())
    except (ValueError, OSError, struct.error) as error:
        parser.error(str(error))
    print(f"Extracted {count} graphics records")


if __name__ == "__main__":
    main()
