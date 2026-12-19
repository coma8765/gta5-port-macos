"""Exercise paired artifact ingestion at the observed replay CLI."""
import copy
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import zlib


def sha(data):
    return hashlib.sha256(data).hexdigest()


def module(stage, physical=False):
    # Minimal function and entry point. The replay test exercises the artifact
    # gate, so no dependency on shader tools or an available Metal device.
    words = [
        0x07230203, 0x00010300, 0, 5, 0,
        0x00020011, 1,  # OpCapability Shader
    ]
    if physical:
        words += [0x00020011, 5347]
    words += [
        0x0003000e, 5348 if physical else 0, 1,
        0x0005000f, stage, 1, 0x6e69616d, 0,
    ]
    if stage == 4:
        words += [0x00030010, 1, 7]  # OriginUpperLeft
    words += [
        0x00020013, 2, 0x00030021, 3, 2,
        0x00050036, 2, 1, 0, 3, 0x000200f8, 4, 0x000100fd, 0x00010038,
    ]
    return struct.pack("<" + "I" * len(words), *words)


capture = subprocess.check_output([sys.argv[2], "replay"], timeout=5)


def metadata(stage, entry, code):
    return dict(version=2, stage=stage, entry_point="main", guest_entry=entry,
                draw=dict(queue=17, sequence=93, packet_word_offset=192,
                          first_vertex=0, vertex_count=6),
                capture_sha256=sha(capture), spirv_sha256=sha(code), spirv_words=len(code) // 4,
                runtime_abi_version=14, bda_abi_version=0, push_constant_offset_bytes=0,
                bindings=[], specialization=[], push_constants=[])


vertex, fragment = module(0), module(4)
vertex_meta = metadata("vertex", 0x300020000, vertex)
fragment_meta = metadata("fragment", 0x300040000, fragment)


def reject(reason, mutate=None, v_code=vertex, f_code=fragment, manifest=None, submission=capture):
    v, f = copy.deepcopy((vertex_meta, fragment_meta))
    if mutate:
        mutate(v, f)
    if submission != capture:
        v["capture_sha256"] = f["capture_sha256"] = sha(submission)
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        files = [root / name for name in ("submission", "vertex", "vertex.json", "fragment", "fragment.json")]
        for path, data in zip(files, (submission, v_code, json.dumps(v).encode(), f_code, json.dumps(f).encode())):
            path.write_bytes(data)
        args = [sys.argv[1], "--submission", files[0], "--first-draw", "--compiled-draw", *files[1:]]
        if manifest is not None:
            metal_lib = root / "translation.metallib"
            metal_info = root / "translation.json"
            metal_lib.write_bytes(b"wrong library")
            metal_info.write_text(json.dumps(manifest))
            args.extend(["--metal-pipeline", metal_lib, metal_info])
        result = subprocess.run(args, capture_output=True, timeout=10)
    assert result.returncode == 1 and result.stdout == b"", result
    assert result.stderr.split()[0] == f"reason={reason}".encode(), result.stderr


reject("unsupported_metal_compiled_pipeline")
# Removing the reset packet preserves byte addresses for the remaining
# DCB packets. The standalone compiled path has no receipt input.
address, count, reset_header = struct.unpack_from("<QII", capture, 32)
assert reset_header == 0xc0001200
bare_flip = capture[:32] + struct.pack("<QI", address + 8, count - 2) + capture[52:-4]
bare_flip += struct.pack("<I", zlib.crc32(bare_flip))
reject("ordered_frame_missing_reset_provenance",
       lambda v, f: [m["draw"].update(packet_word_offset=190) for m in (v, f)],
       submission=bare_flip)
reject("compiled_draw_capture_mismatch", lambda v, f: v.update(capture_sha256="0" * 64))
reject("compiled_module_hash_mismatch", v_code=vertex + b"\0" * 4)
reject("compiled_stage_draw_mismatch", lambda v, f: f["draw"].update(packet_word_offset=267))
reject("compiled_draw_packet_mismatch",
       lambda v, f: [m["draw"].update(packet_word_offset=267) for m in (v, f)])
reject("compiled_draw_shader_mismatch", lambda v, f: v.update(guest_entry=v["guest_entry"] + 256))
reject("invalid_compiled_stage_entry",
       lambda v, f: v.update(spirv_sha256=sha(fragment), spirv_words=len(fragment) // 4), v_code=fragment)
binding = dict(set=0, binding=0, count=1, kind=1, role=0, read_only=True,
               guest_descriptor=[], buffer_extent=[], buffer_read_bound=[])
reject("invalid_compiled_binding", lambda v, f: v.update(bindings=[binding, binding]))
physical = module(0, physical=True)
reject("unsupported_metal_physical_address_abi",
       lambda v, f: v.update(spirv_sha256=sha(physical), spirv_words=len(physical) // 4),
       v_code=physical)
reject("metal_translation_hash_mismatch",
       manifest=dict(version=1, binding_layout="discrete", metallib_sha256="0" * 64,
                     vertex_spirv_sha256=sha(vertex), fragment_spirv_sha256=sha(fragment)))
reject("invalid_compiled_stage_metadata", lambda v, f: f.update(push_constant_offset_bytes=1))
