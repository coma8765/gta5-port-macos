"""Check ordered shader artifacts against the exact PS5S capture."""

from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import hashlib
import json
import struct
import subprocess
import zlib
from pathlib import Path
from typing import NamedTuple

PRODUCER_REVISION = "7251c7a862859da6026950850db2287ae027ba14"


def require(valid, message):
    if not valid:
        raise ValueError(message)


def is_digest(value):
    return isinstance(value, str) and len(value) == 64 and set(value) <= set("0123456789abcdef")


def sha(data):
    return hashlib.sha256(data).hexdigest()


def capture_identity(data):
    magic, version, origin, queue, sequence, pc, count = struct.unpack_from("<4sIIIIQI", data)
    require(magic == b'PS5S' and version == 1, "invalid_capture_version")
    require(zlib.crc32(data[:-4]) == struct.unpack_from('<I', data, len(data) - 4)[0], "invalid_capture_checksum")
    return (origin, queue, sequence, pc), count


def capture_segments(data):
    identity, count = capture_identity(data)
    segments = []
    cursor = 32
    for index in range(3 + count):
        base, units = struct.unpack_from("<QI", data, cursor)
        size = units * 4 if index < 3 else units
        cursor += 12
        require(cursor + size <= len(data) - 4, "invalid_capture_extent")
        segments.append((base, memoryview(data)[cursor:cursor + size]))
        cursor += size
    require(cursor + 4 == len(data), "invalid_capture_extent")
    return identity, segments


def capture_draws(data, *, on_draw=None):
    identity, segments = capture_segments(data)
    return identity, packet_draws(segments, on_draw)


def packet_draws(segments, on_draw=None):
    commands = segments[0][1]
    words = struct.unpack(f"<{len(commands) // 4}I", commands)
    ranges = segments[3:]

    def table(address, size):
        parts = bytearray()
        while len(parts) < size:
            source = next(((base, blob) for base, blob in ranges if base <= address < base + len(blob)), None)
            require(source is not None, "missing_register_table")
            base, blob = source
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
        require(header >> 30 == 3, "unsupported_packet_type")
        end = cursor + 2 + ((header >> 16) & 0x3fff)
        require(end <= len(words), "invalid_packet_extent")
        args = words[cursor + 1:end]
        opcode = (header >> 8) & 255
        if opcode in (0x63, 0x64):
            regs = sh if opcode == 0x63 else uc
            regs.update(table(args[0] | (args[1] << 32), args[3] * 8))
        elif opcode == 0x76:
            sh.update(enumerate(args[1:], args[0]))
        elif opcode == 0x2d:
            require(header == 0xc0012d00 and args[1] == 2, "unsupported_draw_packet")
            if on_draw is not None:
                on_draw(cursor, sh)
            draws.append((cursor, args[0], uc.get(0x24a, 0), stage(sh, 0xc8), stage(sh, 8), uc.get(0x242)))
        cursor = end
    return draws


def entry_point(blob, execution_model):
    require(len(blob) >= 20 and len(blob) % 4 == 0, "invalid_spirv_size")
    words = struct.unpack(f"<{len(blob) // 4}I", blob)
    require(words[0] == 119734787, "invalid_spirv_magic")
    cursor = 5
    entries = []
    while cursor < len(words):
        size = words[cursor] >> 16
        require(size and cursor + size <= len(words), "invalid_spirv_instruction")
        if words[cursor] & 0xffff == 15:
            require(size >= 4, "invalid_spirv_entry")
            name = blob[(cursor + 3) * 4:(cursor + size) * 4].split(b"\0", 1)[0]
            entries.append((words[cursor + 1], name))
        cursor += size
    require(entries == [(execution_model, b'main')], "wrong_spirv_entry")


class ValidatedModule(NamedTuple):
    path: Path
    stage: str
    digest: str


class StageError(ValueError):
    """A failure already attributed to its first stage and packet."""


@contextmanager
def stage_context(stage, offset=None):
    where = stage if offset is None else f"{stage} packet_word_offset={offset}"
    try:
        yield
    except StageError:
        raise
    except OSError as error:
        # Preserve FileNotFoundError for callers that diagnose missing tools.
        raise type(error)(error.errno, f"{where} {error.strerror}", error.filename) from error
    except (KeyError, ValueError, subprocess.CalledProcessError) as error:
        raise StageError(f"{where} {error}") from error


def validate_module(path, stage, validator, offset=None, expected=None):
    with stage_context(stage, offset):
        data = path.read_bytes()
        digest = sha(data)
        require(expected is None or digest == expected, "spirv_digest_mismatch")
        require(stage in ("vertex", "fragment"), "unsupported_stage")
        entry_point(data, 0 if stage == "vertex" else 4)
        subprocess.run([validator, "--target-env", "vulkan1.1", path], check=True)
        require(path.read_bytes() == data, "validated_module_changed")
        return ValidatedModule(path, stage, digest)


def check_bindings(reflection, resources, diagnostics):
    """Check the pinned ABI and static guest reads even on a Metal cache hit."""
    require(reflection["runtime_abi_version"] == 14 and reflection["bda_abi_version"] == 0
            and reflection["push_constant_offset_bytes"] == 0, "unsupported_live_stage_abi")
    for binding in reflection["bindings"]:
        count, role = binding["count"], binding["role"]
        words = binding["guest_descriptor"]
        if role in (0, 1, 2):  # guest buffers, images, samplers
            kind, width = ((1, 4), (4, 8), (6, 4))[role]
            require(count > 0 and binding["kind"] == kind and len(words) == width * count,
                    "invalid_guest_descriptor")
        if role != 0:
            continue
        require(all(len(binding[k]) == count for k in (
            "buffer_read", "buffer_written", "buffer_atomic", "buffer_extent", "buffer_read_bound")),
            "incomplete_guest_buffer_binding")
        for i, read in enumerate(binding["buffer_read"]):
            if not read:
                continue
            address = words[4 * i] | ((words[4 * i + 1] & 0xffff) << 32)
            size = binding["buffer_read_bound"][i]
            if size:
                require(size > 0 and any(lo <= address and address + size <= hi for lo, hi in resources),
                        "missing_guest_buffer_range")
            else:
                require(reflection["stage"] == "fragment" and any(
                    d["stage"] == "fragment_static_buffer" and d["reason"] == "unbounded_buffer_read"
                    and d["guest_address"] == address for d in diagnostics), "missing_storage_diagnostic")


def verify(data, directory, validator, jobs=1):
    return verify_ordered(data, directory, validator, jobs)[0]


def verify_ordered(data, directory, validator, jobs, *, live=False, validated=None):
    identity, segments = capture_segments(data)
    draws = packet_draws(segments)
    resources = [(base, base + len(blob)) for base, blob in segments[3:]]
    capture_sha = sha(data)
    manifest = json.loads((directory / "frame.json").read_bytes())
    require(manifest['version'] == 1, "invalid_manifest_version")
    require(manifest['capture_sha256'] == capture_sha, "capture_digest_mismatch")
    require(tuple((manifest[k] for k in ('origin', 'queue', 'sequence', 'submit_pc'))) == identity, "capture_identity_mismatch")
    require(manifest['rendered'] is manifest['presented'] is False, "invalid_export_status")
    require(manifest['draw_count'] == len(manifest['draws']) == len(draws), "draw_count_mismatch")
    attempts, modules = set(), {}
    compiled = available = with_diagnostics = 0
    for ordinal, (row, draw) in enumerate(zip(manifest["draws"], draws), 1):
        offset, count, first, vs, ps, _ = draw
        require((row['ordinal'], row['packet_word_offset'], row['vertex_count'], row['first_vertex']) == (ordinal, offset, count, first), "draw_packet_mismatch")
        diagnostics = row["missing_or_unsupported_inputs"]
        require(isinstance(diagnostics, list), "invalid_draw_diagnostics")
        keys = []
        for stage, entry in [("vertex", vs), ("fragment", ps)]:
            with stage_context(stage, offset):
                if live or f"{stage}_guest_entry" in row:
                    require(row[f'{stage}_guest_entry'] == entry, "bound_stage_entry_mismatch")
                if stage not in row:
                    continue
                result = row[stage]
                require(entry and result['guest_entry'] == entry, "stage_entry_mismatch")
                request = result["request_sha256"]
                require(is_digest(request), "invalid_stage_request_digest")
                attempts.add(request)
                if "error" in result:
                    require('module' not in result, "failed_stage_has_module")
                    continue
                key = result["module_sha256"]
                require(is_digest(key), "invalid_module_digest")
                require(result['module'] == key + '.spv', "invalid_module_path")
                require(result['reflection'] == f'{offset}-{stage}.json', "invalid_reflection_path")
                module = directory / result["module"]
                reflection = json.loads((directory / result["reflection"]).read_bytes())
                if key not in modules:
                    modules[key] = (module.stat().st_size, stage, offset)
                require(modules[key][1] == stage, "module_execution_model_changed")
                require(reflection['stage'] == stage and reflection['entry_point'] == 'main', "reflection_stage_mismatch")
                require(reflection['version'] == 2 and reflection['guest_entry'] == entry, "reflection_guest_entry_mismatch")
                require(reflection['spirv_sha256'] == key and reflection['spirv_words'] * 4 == modules[key][0], "reflection_spirv_mismatch")
                require(reflection['capture_sha256'] == manifest['capture_sha256'], "reflection_capture_mismatch")
                require(reflection['draw'] == dict(queue=identity[1], sequence=identity[2], packet_word_offset=offset, first_vertex=first, vertex_count=count), "reflection_draw_mismatch")
                if live:
                    check_bindings(reflection, resources, diagnostics)
                keys.append(request)
        with_diagnostics += bool(diagnostics)
        if len(keys) == 2:
            pair = sha((capture_sha + "".join(keys)).encode("ascii"))
            require(row['pair_id'] == pair and row['metal_translation_manifest'] == f'metal/{pair}.json', "translation_pair_identity_mismatch")
            require(row['status'] == ('blocked_inputs' if diagnostics else 'available'), "pair_status_mismatch")
            compiled += 1
            available += not diagnostics
        else:
            require(row['status'] == 'unavailable' and 'pair_id' not in row, "unavailable_pair_status_mismatch")
    require(manifest['compiled_pairs'] == compiled, "compiled_pair_count_mismatch")
    require(manifest['available_pairs'] == available, "available_pair_count_mismatch")
    require(manifest['draws_with_input_diagnostics'] == with_diagnostics, "input_diagnostic_count_mismatch")
    require(manifest['unique_modules'] == len(modules), "module_count_mismatch")
    require(manifest['stage_compile_attempts'] == len(attempts), "request_count_mismatch")
    def validate(key):
        _, stage, offset = modules[key]
        return validate_module(directory / (key + ".spv"), stage, validator, offset, key)

    with ThreadPoolExecutor(max_workers=jobs) as workers:
        checked = list(workers.map(validate, modules))
    if validated is not None:
        validated.update((module.digest, module) for module in checked)
    return manifest, draws
