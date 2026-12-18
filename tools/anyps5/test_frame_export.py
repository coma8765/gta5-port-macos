"""Verify ordered export against the packet stream and the paired entry point."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import zlib


def sha(data):
    return hashlib.sha256(data).hexdigest()


def capture_draws(data):
    magic, version, origin, queue, sequence, pc, count = struct.unpack_from("<4sIIIIQI", data)
    assert magic == b"PS5S" and version == 1
    assert zlib.crc32(data[:-4]) == struct.unpack_from("<I", data, len(data) - 4)[0]
    address, length = struct.unpack_from("<QI", data, 32)
    words = struct.unpack_from(f"<{length}I", data, 44)
    ranges = []
    cursor = 32
    for index in range(3 + count):
        base, units = struct.unpack_from("<QI", data, cursor)
        size = units * 4 if index < 3 else units
        cursor += 12
        if index >= 3:
            ranges.append((base, data[cursor:cursor + size]))
        cursor += size
    assert cursor + 4 == len(data)

    def table(address, size):
        parts = bytearray()
        while len(parts) < size:
            base, blob = next((base, blob) for base, blob in ranges if base <= address < base + len(blob))
            part = blob[address - base:address - base + size - len(parts)]
            parts.extend(part)
            address += len(part)
        return struct.iter_unpack("<II", parts)

    def stage(regs, low):
        if low in regs and low + 1 in regs:
            return (regs[low] << 8) | ((regs[low + 1] & 255) << 40)
        return None

    sh, uc, draws = {}, {}, []
    cursor = 0
    while cursor < len(words):
        header = words[cursor]
        assert header >> 30 == 3
        end = cursor + 2 + ((header >> 16) & 0x3fff)
        args = words[cursor + 1:end]
        opcode = (header >> 8) & 255
        if opcode in (0x63, 0x64):
            regs = sh if opcode == 0x63 else uc
            regs.update(table(args[0] | (args[1] << 32), args[3] * 8))
        elif opcode == 0x76:
            sh.update(enumerate(args[1:], args[0]))
        elif opcode == 0x2d:
            draws.append((cursor, args[0], uc.get(0x24a, 0), stage(sh, 0xc8), stage(sh, 8)))
        cursor = end
    assert cursor == len(words)
    return (origin, queue, sequence, pc), draws


def entry_point(blob, execution_model):
    words = struct.unpack(f"<{len(blob) // 4}I", blob)
    assert words[0] == 0x07230203
    cursor = 5
    entries = []
    while cursor < len(words):
        size = words[cursor] >> 16
        assert size and cursor + size <= len(words)
        if words[cursor] & 0xffff == 15:
            name = blob[(cursor + 3) * 4:(cursor + size) * 4].split(b"\0", 1)[0]
            entries.append((words[cursor + 1], name))
        cursor += size
    assert entries == [(execution_model, b"main")]


def verify(data, directory, validator):
    identity, draws = capture_draws(data)
    manifest = json.loads((directory / "frame.json").read_bytes())
    assert manifest["version"] == 1
    assert manifest["capture_sha256"] == sha(data)
    assert tuple(manifest[k] for k in ("origin", "queue", "sequence", "submit_pc")) == identity
    assert manifest["rendered"] is manifest["presented"] is False
    assert manifest["draw_count"] == len(manifest["draws"]) == len(draws)
    attempts, modules = set(), {}
    compiled = available = with_diagnostics = 0
    for ordinal, (row, draw) in enumerate(zip(manifest["draws"], draws), 1):
        offset, count, first, vs, ps = draw
        assert (row["ordinal"], row["packet_word_offset"], row["vertex_count"], row["first_vertex"]) == (
            ordinal, offset, count, first
        )
        keys = []
        for model, stage, entry in [(0, "vertex", vs), (4, "fragment", ps)]:
            if f"{stage}_guest_entry" in row:
                assert row[f"{stage}_guest_entry"] == entry
            if stage not in row:
                continue
            result = row[stage]
            assert result["guest_entry"] == entry
            request = result["request_sha256"]
            attempts.add(request)
            if "error" in result:
                assert "module" not in result
                continue
            key = result["module_sha256"]
            assert result["module"] == key + ".spv"
            assert result["reflection"] == f"{offset}-{stage}.json"
            module = directory / result["module"]
            reflection = json.loads((directory / result["reflection"]).read_bytes())
            if key not in modules:
                blob = module.read_bytes()
                assert sha(blob) == key
                entry_point(blob, model)
                subprocess.run([validator, "--target-env", "vulkan1.1", module], check=True)
                modules[key] = len(blob)
            assert reflection["stage"] == stage and reflection["entry_point"] == "main"
            assert reflection["version"] == 2 and reflection["guest_entry"] == entry
            assert reflection["spirv_sha256"] == key and reflection["spirv_words"] * 4 == modules[key]
            assert reflection["capture_sha256"] == manifest["capture_sha256"]
            assert reflection["draw"] == dict(queue=identity[1], sequence=identity[2],
                                              packet_word_offset=offset, first_vertex=first, vertex_count=count)
            keys.append(request)
        diagnostics = row["missing_or_unsupported_inputs"]
        with_diagnostics += bool(diagnostics)
        if len(keys) == 2:
            pair = sha((sha(data) + "".join(keys)).encode("ascii"))
            assert row["pair_id"] == pair and row["metal_translation_manifest"] == f"metal/{pair}.json"
            assert row["status"] == ("blocked_inputs" if diagnostics else "available")
            compiled += 1
            available += not diagnostics
        else:
            assert row["status"] == "unavailable" and "pair_id" not in row
    assert manifest["compiled_pairs"] == compiled
    assert manifest["available_pairs"] == available
    assert manifest["draws_with_input_diagnostics"] == with_diagnostics
    assert manifest["unique_modules"] == len(modules)
    assert manifest["stage_compile_attempts"] == len(attempts)
    return manifest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exporter", type=Path)
    parser.add_argument("capture", type=Path)
    parser.add_argument("validator", type=Path)
    args = parser.parse_args()
    os.umask(0o077)
    env = dict(os.environ, ANYPS5_NO_SHADER_CACHE="1")
    data = args.capture.read_bytes()
    with tempfile.TemporaryDirectory() as work:
        out = Path(work) / "frame"
        command = [args.exporter.resolve(), "--frame", args.capture.resolve(), out]
        result = subprocess.run(command, env=env, capture_output=True)
        manifest = verify(data, out, args.validator.resolve())
        supported = manifest["draw_count"] > 0 and manifest["available_pairs"] == manifest["draw_count"]
        assert result.returncode == (0 if supported else 3)
        original = (out / "frame.json").read_bytes()
        assert subprocess.run(command, env=env, capture_output=True).returncode == 1
        assert (out / "frame.json").read_bytes() == original
        corrupted = Path(work) / "corrupted.ps5s"
        corrupted.write_bytes(data[:-1] + bytes([data[-1] ^ 1]))
        bad = Path(work) / "bad"
        assert subprocess.run([command[0], "--frame", corrupted, bad], env=env, capture_output=True).returncode == 1
        assert not bad.exists()
        first = manifest["draws"][0]
        if "pair_id" in first:
            pair = Path(work) / "pair"
            subprocess.run([command[0], "--pair", command[2], pair], env=env, check=True, capture_output=True)
            for stage in ("vertex", "fragment"):
                assert (pair / f"{stage}.spv").read_bytes() == (out / first[stage]["module"]).read_bytes()
                assert (pair / f"{stage}.json").read_bytes() == (out / first[stage]["reflection"]).read_bytes()
        print(f"verified draws={manifest['draw_count']} compiled_pairs={manifest['compiled_pairs']} "
              f"unique_modules={manifest['unique_modules']}")


if __name__ == "__main__":
    main()
