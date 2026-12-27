"""Exercise registered target selection and interleaved fills at the replay CLI."""
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import zlib


capture = subprocess.check_output([sys.argv[2], "ordered_frame"], timeout=5)
capture_hash = hashlib.sha256(capture).hexdigest()


def run(address, *, slot=0, hash_value=capture_hash, renderer="generated_profiles",
        draws=(), data=capture, prefix=None, plan=False, files=None,
        registration_hash=None, row_bytes=1280, receipt=None, embedded=False):
    with tempfile.TemporaryDirectory() as directory:
        base = Path(directory)
        submission, manifest, registration = (base / name for name in ("capture.ps5s", "frame.json", "registration.json"))
        submission.write_bytes(data)
        manifest.write_text(json.dumps(dict(version=1, capture_sha256=hash_value, renderer=renderer,
                                           queue=1, sequence=struct.unpack_from("<I", data, 16)[0], draws=draws)))
        record = dict(
            version=1, capture_sha256=registration_hash or hashlib.sha256(data).hexdigest(),
            handle=1, slot=slot, address=address, width=320, height=180, row_bytes=row_bytes)
        record.update(receipt or {})
        registration.write_text(json.dumps(dict(submission_registration=record) if embedded else record))
        if files:
            for name, payload in files.items():
                (base / name).write_bytes(payload)
        mode = "--ordered-plan" if plan else "--ordered-frame" if prefix is None else "--ordered-prefix"
        args = [sys.argv[1], "--submission", submission, mode, manifest, "--registration", registration]
        if prefix is not None:
            args.append(str(prefix))
        return subprocess.run(args, capture_output=True, timeout=20)


def reject(result, reason):
    assert result.returncode == 1 and not result.stdout, result
    assert result.stderr.split()[0] == ("reason=" + reason).encode(), result.stderr


base = 0x200000000
early = base + 0x100000
latest = base + 12 * 0x100000
reject(run(latest, slot=1), "ordered_flip_registration_mismatch")
reject(run(latest, row_bytes=3 * 128 * 4), "ordered_flip_pitch_unsupported")
slot1_capture = subprocess.check_output([sys.argv[2], "ordered_slot1"], timeout=5)
slot1_hash = hashlib.sha256(slot1_capture).hexdigest()
reject(run(latest, data=slot1_capture, hash_value=slot1_hash), "ordered_flip_registration_mismatch")
reject(run(latest, slot=1, data=slot1_capture, hash_value=slot1_hash, registration_hash=capture_hash),
       "ordered_registration_capture_mismatch")
stale_capture = subprocess.check_output([sys.argv[2], "ordered_stale_flip"], timeout=5)
reject(run(latest, data=stale_capture, hash_value=hashlib.sha256(stale_capture).hexdigest()),
       "ordered_flip_target_not_rendered")
reject(run(latest, hash_value="0" * 64), "ordered_frame_capture_mismatch")
reject(run(base), "ordered_flip_target_not_rendered")
reject(run(latest, renderer="compiled"), "missing_ordered_draw_artifact")
reject(run(latest, renderer="compiled", prefix=1), "missing_ordered_draw_artifact")
reject(run(latest, renderer="compiled", prefix=0), "invalid_ordered_prefix_count")
reject(run(latest, prefix=1), "ordered_prefix_requires_compiled_artifacts")
def receipt_for(data, address_order, writer):
    queue, sequence, submit_pc = struct.unpack_from("<IIQ", data, 12)
    dcb_address, dcb_words = struct.unpack_from("<QI", data, 32)
    return dict(status="matched", queue=queue, sequence=sequence, submit_pc=submit_pc,
                dcb_address=dcb_address, dcb_words=dcb_words, slot_addresses=address_order,
                flip_packet_word_offset=2, attachment_draw_word_offset=writer)


baseline = run(latest, plan=True)
assert baseline.returncode == 0 and not baseline.stdout, baseline.stderr
writer = int(dict(field.split("=", 1) for field in baseline.stderr.decode().split()[1:])["writer_offset"])
receipt = receipt_for(capture, [latest, early], writer)
slot1_receipt = receipt_for(slot1_capture, [early, latest], writer)
for result in (
    run(latest, plan=True, receipt=receipt, embedded=True),
    run(latest, plan=True, slot=1, data=slot1_capture, hash_value=slot1_hash,
        receipt=dict(slot1_receipt, version=2, slot_start=1, slot_addresses=[latest, early, base])),
    run(latest, plan=True, slot=1, data=slot1_capture, hash_value=slot1_hash, receipt=slot1_receipt),
):
    assert result.returncode == 0 and not result.stdout, result.stderr
    assert b"registration_receipt=verified" in result.stderr, result.stderr
for changes, reason in (
    (dict(version=2, slot_start=1), "ordered_registration_receipt_slot_mismatch"),
    (dict(version=2, slot_start=0, slot_addresses=[latest, early, latest + 65536]),
     "ordered_registration_receipt_slot_overlap"),
    (dict(slot_start=1), "ordered_registration_receipt_slot_mismatch"),
    (dict(status="rejected"), "ordered_registration_receipt_unmatched"),
    (dict(slot_addresses=[early, latest]), "ordered_registration_receipt_slot_mismatch"),
    (dict(slot_addresses=[latest, latest]), "ordered_registration_receipt_slot_mismatch"),
    (dict(slot_addresses=[latest, early + 1]), "tiled_alignment"),
    (dict(slot_addresses=[latest, latest + 65536]), "ordered_registration_receipt_slot_overlap"),
    (dict(queue=receipt["queue"] + 1), "ordered_registration_receipt_submission_mismatch"),
    (dict(sequence=receipt["sequence"] + 1), "ordered_registration_receipt_submission_mismatch"),
    (dict(submit_pc=receipt["submit_pc"] + 4), "ordered_registration_receipt_submission_mismatch"),
    (dict(dcb_address=receipt["dcb_address"] + 4), "ordered_registration_receipt_submission_mismatch"),
    (dict(dcb_words=receipt["dcb_words"] - 1), "ordered_registration_receipt_submission_mismatch"),
    (dict(flip_packet_word_offset=3), "ordered_registration_receipt_flip_mismatch"),
    (dict(attachment_draw_word_offset=writer - 1), "ordered_registration_receipt_writer_mismatch"),
):
    reject(run(latest, plan=True, receipt=dict(receipt, **changes)), reason)
reject(run(latest, plan=True, receipt=receipt, registration_hash="0" * 64),
       "ordered_registration_capture_mismatch")

# Mark a generated submission as live to exercise the receipt requirement
# before any shader artifacts or Metal work are needed.
live_control = bytearray(capture)
struct.pack_into("<I", live_control, 8, 2)
struct.pack_into("<I", live_control, len(live_control) - 4, zlib.crc32(live_control[:-4]))
live_control_hash = hashlib.sha256(live_control).hexdigest()
reject(run(latest, data=live_control, hash_value=live_control_hash, renderer="compiled"),
       "missing_ordered_registration_receipt")
reject(run(latest, data=live_control, hash_value=live_control_hash, renderer="compiled", receipt=receipt),
       "missing_ordered_draw_artifact")

# A resumed submission must supply intact, bounded tile inputs before planning.
tile = bytes(65536)
name = "initial-attachment-0.tiled"
initial = dict(address=0x800000, width=64, height=64, format=0, bytes=len(tile),
               file=name, sha256=hashlib.sha256(tile).hexdigest())
reject(run(latest, data=live_control, hash_value=live_control_hash, renderer="compiled",
           receipt=dict(receipt, initial_attachments=[initial])), "initial_attachments_require_full_live_receipt")
resumed = bytearray(live_control)
struct.pack_into("<I", resumed, 16, 2)
struct.pack_into("<I", resumed, len(resumed) - 4, zlib.crc32(resumed[:-4]))
for changes, reason in (
    (dict(bytes=1), "invalid_initial_attachment_extent"),
    (dict(file="../" + name), "invalid_initial_attachment_path"),
    (dict(sha256="0" * 64), "initial_attachment_hash_mismatch"),
    ({}, "missing_ordered_draw_artifact"),
):
    saved = dict(receipt, sequence=2, queue_initial_state="after_suspend", suspend_after_sequence=1,
                 initial_attachments=[dict(initial, **changes)])
    reject(run(latest, data=resumed, hash_value=hashlib.sha256(resumed).hexdigest(), renderer="compiled",
               receipt=saved, files={name: tile}, plan=True), reason)

manifest_capture = subprocess.check_output([sys.argv[2], "ordered_manifest_rows"], timeout=5)
manifest_hash = hashlib.sha256(manifest_capture).hexdigest()


def run_manifest_row(row, *, files=None, **options):
    return run(early, hash_value=manifest_hash, renderer="compiled", data=manifest_capture,
               draws=[] if row is None else [row], files=files, **options)


missing_row = run_manifest_row(None)
reject(missing_row, "missing_ordered_draw_artifact")
fields = dict(field.split("=", 1) for field in missing_row.stderr.decode().split())
offset = int(fields["packet_word_offset"])
packet = dict(ordinal=1, packet_word_offset=offset, first_vertex=0, vertex_count=6)
unavailable = dict(packet, status="unavailable")
reject(run_manifest_row(dict(unavailable, packet_word_offset=offset + 1)),
       "ordered_frame_artifact_identity_mismatch")
for options in ({}, {"prefix": 1}, {"plan": True}):
    reject(run_manifest_row(unavailable, **options), "ordered_draw_artifact_unavailable")
    reject(run_manifest_row(dict(packet, status="unknown"), **options), "invalid_ordered_draw_status")
    reject(run_manifest_row(dict(packet, status="blocked_inputs",
                                 missing_or_unsupported_inputs=[]), **options),
           "ordered_draw_status_mismatch")
    reject(run_manifest_row(dict(packet, status="available",
                                 missing_or_unsupported_inputs=[{"reason": "missing_range"}]), **options),
           "ordered_draw_status_mismatch")


def binding(index, kind, role, descriptors, extents=()):
    count = len(descriptors) // (8 if kind == 4 else 4)
    return dict(set=0, binding=index, kind=kind, role=role, count=count, read_only=True,
                guest_descriptor=descriptors, buffer_extent=list(extents), buffer_read_bound=list(extents),
                buffer_written=[False] * count, buffer_atomic=[False] * count)


def artifacts(viewport_bytes):
    pair, files = {}, {}
    # The ordered planner checks the SPIR-V framing and entry point. This
    # generated control never submits the stub modules to a Metal pipeline.
    for stage, mode, guest_entry, bindings in (
        ("vertex", 0, 0x300020000, [
            binding(0, 1, 0, [0x13000, 0x100000, 1, 0, 0x14000, 0x100000, 1, 0],
                    [viewport_bytes, 8])]),
        ("fragment", 4, 0x300040000, [
            dict(binding(68, 4, 1, [base >> 8, 0xc3800000, (179 << 14) | (319 >> 2),
                                    0x91b00fac, 0, 0x700000, 0, 0]),
                 image_shape=1, image_samplers=[1]),
            binding(122, 6, 2, [0x92, 0xfff000, 0x05000000, 0])]),
    ):
        words = [0x07230203, 0x00010300, 0, 5, 0, 0x00020011, 1,
                 0x0003000e, 0, 1, 0x0005000f, mode, 1, 0x6e69616d, 0]
        code = struct.pack("<" + "I" * len(words), *words)
        digest = hashlib.sha256(code).hexdigest()
        module, reflection = f"{stage}.spv", f"{stage}.json"
        pair[stage] = dict(module=module, module_sha256=digest, reflection=reflection)
        files[module] = code
        files[reflection] = json.dumps(dict(
            version=2, stage=stage, entry_point="main", guest_entry=guest_entry,
            capture_sha256=manifest_hash, spirv_sha256=digest, spirv_words=len(words),
            draw=dict(queue=1, sequence=1, packet_word_offset=offset, first_vertex=0, vertex_count=6),
            runtime_abi_version=14, bda_abi_version=0, push_constant_offset_bytes=0,
            push_constants=[0, 0, 0, 0], bindings=bindings, specialization=[])).encode()
    return pair, files


pair, files = artifacts(8)
available = dict(packet, **pair, status="available", missing_or_unsupported_inputs=[])
validated = run_manifest_row(available, files=files, plan=True)
assert validated.returncode == 0 and not validated.stdout, validated
assert validated.stderr.startswith(b"ordered_plan validated=true draws=1 "), validated.stderr
for options in ({}, {"prefix": 1}, {"plan": True}):
    rejected = dict(available, status="blocked_inputs",
                    missing_or_unsupported_inputs=[{"stage": "linkage", "reason": "missing_vertex_parameter_export"}])
    reject(run_manifest_row(rejected, files=files, **options), "ordered_draw_inputs_blocked")

    stale = dict(available, status="blocked_inputs",
                 missing_or_unsupported_inputs=[{"stage": "vertex_static_buffer", "reason": "missing_range"}])
    reject(run_manifest_row(stale, files=files, **options), "ordered_draw_inputs_blocked")

    missing_pair, missing_files = artifacts(16)
    reject(run_manifest_row(dict(stale, **missing_pair), files=missing_files, **options),
           "missing_compiled_storage_range")

for fixture, reason in (("ordered_sampled_release", "replay_memory_write_alias"),
                        ("ordered_target_release", "replay_memory_write_alias"),
                        ("ordered_unknown_release", "unsupported_replay_memory_write")):
    data = subprocess.check_output([sys.argv[2], fixture], timeout=5)
    reject(run(latest, hash_value=hashlib.sha256(data).hexdigest(), data=data), reason)

first, last = run(early), run(latest)
if first.returncode == 77:
    assert not first.stdout and last.returncode == 77 and not last.stdout
    sys.exit(77)
for result in (first, last):
    assert result.returncode == 0 and len(result.stdout) == 320 * 180 * 4, result.stderr
    fields = dict(x.split("=", 1) for x in result.stderr.decode().split()[1:])
    assert fields["completed"] == "true" and fields["draws"] == "6", fields
    assert fields["groups"] == "3" and fields["flip_slot"] == "0", fields
    assert fields["presented"] == "false", fields
    assert fields["row_bytes"] == "1280" and fields["bytes"] == str(320 * 180 * 4), fields
assert first.stdout != last.stdout, "Both registrations selected the same image"
slot1 = run(latest, slot=1, data=slot1_capture, hash_value=slot1_hash, receipt=slot1_receipt)
assert slot1.returncode == 0 and slot1.stdout == last.stdout, slot1.stderr
assert b"flip_slot=1" in slot1.stderr, slot1.stderr
assert b"registration_receipt=verified" in slot1.stderr, slot1.stderr
again = run(latest)
assert (again.returncode, again.stdout, again.stderr) == (last.returncode, last.stdout, last.stderr)
