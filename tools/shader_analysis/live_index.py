"""Compare a trusted prepared v2 index's recorded shader allocations to a static inventory.

This checks evidence in saved packs. It neither calculates live draw keys nor loads
Metal code. Artifacts can be reused only after the renderer's own validation.
"""
from collections import Counter
import hashlib
import json
from pathlib import Path
import re
import struct
import zlib


def check(condition, message):
    if not condition:
        raise ValueError(message)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def read(path, limit=32 << 20):
    with path.open("rb") as stream:
        data = stream.read(limit + 1)
    check(0 < len(data) <= limit, "Invalid size for " + path.name)
    return data


def resources(blob):
    magic, version, origin, queue, sequence, pc, count = struct.unpack_from("<4sIIIIQI", blob)
    check((magic, version, origin) == (b"PS5S", 1, 2), "Expected a live PS5S v1 capture")
    check(zlib.crc32(blob[:-4]) == struct.unpack_from("<I", blob, len(blob)-4)[0], "Bad capture checksum")
    cursor, result = 32, {}
    for index in range(3 + count):
        address, size = struct.unpack_from("<QI", blob, cursor)
        cursor += 12
        if index < 3:
            size *= 4
        check(size <= len(blob)-4-cursor, "Truncated capture")
        if index >= 3:
            check(address not in result, "Ambiguous capture resource")
            result[address] = sha(memoryview(blob)[cursor:cursor+size])
        cursor += size
    check(cursor == len(blob)-4, "Bad capture extent")
    return sequence, result


def artifact(root, name, digest, cache, *, library=False):
    folder, suffix = ("artifacts", ".metallib") if library else ("metal", ".json")
    path = Path(name)
    check(len(path.parts) == 2 and path.parent == Path(folder) and path.suffix == suffix,
          "Invalid pack artifact path")
    if path not in cache:
        data = read(root / path)
        check(sha(data) == digest, "Artifact digest mismatch")
        if library:
            check(data.startswith(b"MTLB"), "Invalid Metal library header")
        cache[path] = (digest, None if library else json.loads(data))
    check(cache[path][0] == digest, "Conflicting artifact identity")
    return cache[path][1]


def audit(index_path, shaders):
    index = json.loads(read(index_path, 4 << 20))
    check(index["version"] == 2 and 0 < len(index["sources"]) <= 512, "Expected a prepared v2 index")
    hits, keys, libraries = Counter(), set(), set()
    graphics = {(s.stage, s.digest): s for s in shaders if s.stage in ("pixel", "primitive")}
    total = matched = 0
    for source in index["sources"]:
        base = Path(source["frame_directory"])
        check(base.is_absolute() and 0 < len(source["keys"]) <= 128, "Invalid index source")
        for key in source["keys"]:
            check(re.fullmatch("[0-9a-f]{64}", key) and key not in keys, "Invalid or duplicate draw key")
            keys.add(key)
        frame = read(base / "frame.ps5s", 16 << 20)
        seq, allocations = resources(frame)
        frame_hash = sha(frame)
        manifest = read(base / "export/frame.json")
        manifest_hash = sha(manifest)
        exported = json.loads(manifest)
        directory = base / "pack"
        payload = read(directory / "pack.json")
        check(sha(payload) == source.get("pack_sha256"), "Missing or changed prepared pack digest")
        pack = json.loads(payload)
        check(pack["capture_sha256"] == exported["capture_sha256"] == frame_hash
              and manifest_hash == pack["source_frame_sha256"]
              and pack["sequence"] == seq == exported["sequence"]
              and len(pack["draws"]) == pack["draw_count"] == len(exported["draws"]) == exported["draw_count"],
              "Inconsistent capture, export or pack")
        cache = {}
        for row, original in zip(pack["draws"], exported["draws"]):
            check(row["packet_word_offset"] == original["packet_word_offset"]
                  and row["pair_id"] == original["pair_id"] and row["status"] == "translated",
                  "Untranslated or mismatched draw")
            tr = artifact(directory, row["metal_translation_manifest"],
                          row["metal_translation_manifest_sha256"], cache)
            check(tr["status"] == "translated" and tr["pair_id"] == row["pair_id"]
                  and tr["capture_sha256"] == frame_hash and tr["source_frame_sha256"] == manifest_hash
                  and tr["toolchain_sha256"] == pack["toolchain_sha256"], "Mismatched translation")
            artifact(directory, tr["artifact_path"], tr["artifact_sha256"], cache, library=True)
            libraries.add(tr["artifact_sha256"])
            total += 1
            both = True
            for label, stage in (("vertex", "primitive"), ("fragment", "pixel")):
                entry = row[label]["guest_entry"]
                check(entry == original[label]["guest_entry"] and entry in allocations
                      and row[label]["status"] == "translated", "Unknown captured shader entry")
                shader = graphics.get((stage, allocations[entry]))
                if shader:
                    hits[shader.id] += 1
                else:
                    both = False
            matched += int(both)
    return hits, dict(captures=len(index["sources"]), declared_keys=len(keys), recorded_draws=total,
                      matched_draws=matched, library_digests=len(libraries),
                      matched_shaders=len(hits), unobserved_shaders=len(graphics)-len(hits),
                      matched_with_direct_failure=sum(s.id in hits and s.checks["direct_msl"] == "failed"
                                                      for s in graphics.values()))
