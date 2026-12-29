"""Offline replay has no dependency on a game, save state or live runtime."""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import zlib

replay, fixture = sys.argv[1:]


def run(path, output=None, status=0):
    mode = ["--render", "--output", output] if output else ["--analyze-all"]
    result = subprocess.run([replay, path, *mode], capture_output=True, text=True)
    assert result.returncode == status, result
    return [json.loads(line) for line in result.stdout.splitlines()]


def triangle(path):
    base = 0x100001000
    commands = [0xc0057600, 0, 0xff3c2814, 1, 0x2000, 1, 1, 0xc0012d00, 3, 2,
                0xc0064900, 7, 0, 0, 0, 0, 0, 0]
    vertex = [0x01030000, 0x01030100, 0x01030001]
    fragment = [0x7e0002ff, 0x3f800000, 0x020f0100]
    texture = bytes([220, 40, 60, 128, 20, 240, 60, 128, 20, 40, 220, 128, 255, 255, 255, 255])
    data = bytearray(struct.pack("<4s4IQI", b"PS5S", 1, 1, 1, 1, base + 64, 1))
    for start, words in [(256, commands), (340, vertex), (328, fragment)]:
        data += struct.pack(f"<QI{len(words)}I", base + start, len(words), *words)
    data += struct.pack("<QI", base + 4096, len(texture)) + texture
    path.write_bytes(data + struct.pack("<I", zlib.crc32(data)))


with tempfile.TemporaryDirectory() as temp:
    root = Path(temp)
    prefix = root / "prefix"
    subprocess.run([fixture, prefix, "prefix"], check=True)
    assert not (prefix / "rejected.ps5gpu").exists()
    # The same replayable packets must not certify an unrelated restored suffix.
    gap, dest = root / "gap", root / "gap-out"
    subprocess.run([fixture, gap, "gap"], check=True)
    for rows in (run(gap), run(gap, dest, 1)):
        assert rows[0]["type"] == "missing_prefix"
        assert rows[-2]["replay"] == "missing_evidence" and not rows[-2]["prefix_complete"]
        assert rows[-1]["frames"] == 0 and not dest.exists()
    limited = root / "limited"
    subprocess.run([fixture, limited, "limited"], check=True)
    rows = run(limited, root / "limited-out", 1)
    assert rows[-2]["reason"] == "original_failure" and rows[-2]["stage"] == "execute"
    assert rows[-2]["replay"] == "missing_evidence" and not rows[-2]["commands_complete"]
    assert rows[-1]["submissions"] == 0 and not (limited / "1").exists()
    for mode, outcome in [("reject", "reproduced"), ("missing", "missing_evidence"),
                          ("mismatch", "mismatch"), ("success", "mismatch"), ("no-root", "missing_evidence")]:
        path = root / mode
        subprocess.run([fixture, path, mode], check=True)
        count = 0 if mode == "no-root" else 2
        side = path / "rejected.ps5gpu"
        assert side.stat().st_mode & 0o077 == 0
        assert not (path / "3").exists()
        if count:
            assert (path / "stream.ps5gpu").read_bytes() == (prefix / "stream.ps5gpu").read_bytes()
        inventory = run(path)
        assert inventory[-2]["replay"] == ("missing_evidence" if "missing" in outcome else "not_requested")
        dest = root / (mode + "-out")
        rows = run(path, dest, int(mode != "reject"))
        attempt, summary = rows[-2:]
        assert len(rows) == count + 2 and attempt["type"] == "rejected_attempt"
        assert attempt["after"] == summary["submissions"] == count
        assert attempt["replay"] == outcome and attempt["commands_complete"] == bool(count)
        assert attempt["resources_complete"] == (outcome != "missing_evidence")
        assert "retired_at_capture" not in attempt and "writes" not in attempt
        assert not list(dest.iterdir()) and summary["frames"] == summary["blank_flips"] == 0
        if mode == "success":
            assert attempt["unexpected_success"]
        if mode == "mismatch":
            assert attempt["observed"]["reason"] == "unsupported_operation"
    journal = root / "reject/stream.ps5gpu"
    body = journal.read_bytes().rsplit(b"end ", 1)[0].replace(b"suspend 1 1", b"suspend 2 1")
    journal.write_bytes(body + f"end 2 {zlib.crc32(body)}\n".encode())
    assert run(journal.parent, status=1)[-1]["reason"] == "rejection_prefix_mismatch"
    side = root / "missing/rejected.ps5gpu"
    side.write_bytes(side.read_bytes()[:-1])
    assert run(side.parent, status=1)[-1]["reason"] == "rejection_checksum"

    stream = root / "capture"
    subprocess.run([fixture, stream], check=True)
    rows = run(stream)
    assert [r["retired_at_capture"] for r in rows[:-1]] == [True, True, False]
    assert all(not r["analysis"]["executed"] for r in rows[:-1])
    assert rows[1]["analysis"]["finding_count"] == 0
    assert rows[1]["analysis"]["label_dependencies"] == [
        {"packet_offset": 0, "address": 0x100002000, "bytes": 8, "producer_index": 1}]
    assert rows[2]["analysis"]["finding_count"] and rows[-1]["submissions"] == 3
    rows = run(stream, root / "partial", 1)
    assert [r["images"] for r in rows[:-1]] == [0, 0]
    assert rows[0]["writes"][0]["crc32"] == zlib.crc32(struct.pack("<Q", 0x803cf014803c28dc))
    assert rows[1]["writes"][0]["crc32"] == zlib.crc32(bytes(8))
    assert rows[-1]["reason"] == "unsupported_operation"
    assert not list((root / "partial").iterdir())
    index = stream / "stream.ps5gpu"
    original = index.read_bytes()
    index.unlink()
    assert run(stream, status=1)[0]["reason"] == "missing_stream_index"
    index.write_bytes(original.rsplit(b"end ", 1)[0])
    assert run(stream, status=1)[0]["reason"] == "unfinished_capture"
    index.write_bytes(original.replace(b"submit 2 1 2", b"submit 2 1 4"))
    assert run(stream, status=1)[0]["reason"] == "queue_sequence_gap"
    body = b"".join(line for line in original.splitlines(True)
                    if not line.startswith((b"clock ", b"end ")))
    index.write_bytes(body + f"end 3 {zlib.crc32(body)}\n".encode())
    assert run(stream)[0]["analysis"]["findings"][0]["reason"] == "missing_release_timestamp"
    assert run(stream, root / "no-clock", 1)[0]["reason"] == "missing_release_timestamp"
    index.write_bytes(original)
    sidecar = stream / "1/ranges.bin"
    sidecar.write_bytes(sidecar.read_bytes()[:-1])
    (stream / "2/frame.ps5s").write_bytes((stream / "3/frame.ps5s").read_bytes())
    rows = run(stream, status=1)
    assert rows[0]["reason"] == "capture_resource_checksum"
    assert rows[1]["reason"] == "capture_submission_checksum"
    assert rows[2]["sequence"] == 3 and rows[-1]["failed_inputs"] == 2

    path = root / "triangle.ps5s"
    triangle(path)
    assert run(path)[0]["origin"] == "generated"
    reference = subprocess.run([replay, path], capture_output=True)
    if reference.returncode == 77:
        sys.exit(77)
    assert reference.returncode == 0, reference.stderr
    output = root / "images"
    rows = run(path, output)
    assert rows[-1]["frames"] == 1
    assert rows[0]["image"]["registered_flip"] is False
    assert rows[0]["image"]["rgba_crc32"] == zlib.crc32(reference.stdout)
    png = (output / "frame-1.png").read_bytes()
    width, height = struct.unpack_from(">II", png, 16)
    start = png.index(b"IDAT")
    data = zlib.decompress(png[start+4:])
    stride = 4 * width + 1
    assert len(data) == stride * height and not any(data[::stride])
    assert b"".join(data[i+1:i+stride] for i in range(0, len(data), stride)) == reference.stdout
    assert run(path, output, 1)[0]["reason"] == "output_directory_create"

    registered = root / "registered"
    subprocess.run([fixture, registered, "display"], check=True)
    assert run(registered)[0]["display"]["addresses"] == [0x200300000, 0x200400000]
    image = run(registered, root / "matched")[0]
    assert image["origin"] == "generated"
    assert image["image"] == dict(width=320, height=180, nonblack_pixels=320*180,
                                  rgba_crc32=zlib.crc32(bytes((255, 0, 0, 255))*320*180),
                                  registered_flip=True)
    index = registered / "stream.ps5gpu"
    body = index.read_bytes().rsplit(b"end ", 1)[0]
    bgra = body.replace(b" 0 0 570425344", b" 0 0 0")
    index.write_bytes(bgra + f"end 1 {zlib.crc32(bgra)}\n".encode())
    blue = run(registered, root / "bgra")[0]["image"]
    assert blue["registered_flip"] and blue["nonblack_pixels"] == 320*180
    assert blue["rgba_crc32"] == zlib.crc32(bytes((0, 0, 255, 255))*320*180)
    for i, (old, new, error) in enumerate([
            (b" 0 0 570425344", b" 0 0 17", "invalid_display_registration"),
            (b"display 1 ", b"display 2 ", "ordered_flip_registration_mismatch"),
            (str(0x200300000).encode(), str(0x200400000).encode(), "overlapping_display_buffers"),
            (str(0x200300000).encode(), str(0x200000000).encode(), "ordered_flip_target_not_rendered"),
            (b" 0 0 570425344", b" 1 320 570425344", "unsupported_display_format")]):
        changed = body.replace(old, new)
        assert changed != body
        index.write_bytes(changed + f"end 1 {zlib.crc32(changed)}\n".encode())
        failed = root / f"rejected-{i}"
        assert run(registered, failed, 1)[0]["reason"] == error
        assert not list(failed.glob("*.png"))

    # Predicated nested work is inventoried even when its execution is unknown.
    path = root / "nested.ps5s"
    base = 0x100001000
    jump = [0xc0023f01, 0x2000, 1, 7]
    commands = [0xc0022000, 0x31100, 0x2020, 1, *jump,
                0xc004105c, 1, 0, 0, 7, 0]
    nested = [0xc0012d00, 3, 2, *jump]
    data = bytearray(struct.pack("<4s4IQI", b"PS5S", 1, 1, 1, 1, base + 64, 1))
    for start, words in [(256, commands), (340, [1]), (328, [2])]:
        data += struct.pack(f"<QI{len(words)}I", base + start, len(words), *words)
    data += struct.pack("<QI10I", base + 4096, 40, *nested, 0, 0, 0)
    path.write_bytes(data + struct.pack("<I", zlib.crc32(data)))
    control = run(path)[0]["control"]
    assert not control["executed"] and not control["truncated"]
    pred, indirect, cycle, inventory, flip = control["events"]
    assert pred["captured"] and indirect["predicated"]
    assert cycle["reason"] == "indirect_cycle"
    assert {"opcode": 0x2d, "count": 1} in inventory["opcodes"]
    assert flip["reason"] == "missing_flip_registration" and flip["argument"] == 7
    for index, offset, reason in [(0, 0, "invalid_dispatch_index"),
                                  (1, 1, "not_packet_boundary"),
                                  (1, 4, "expected_direct_dispatch")]:
        result = subprocess.run([replay, path, "--probe-dispatch", str(index), str(offset)],
                                capture_output=True, text=True)
        assert result.returncode == 1 and json.loads(result.stdout)["reason"] == reason, result

    # Initial zero is not a branch verdict. Inspect all nested dependencies,
    # including entries after a missing list, without applying any SH writes.
    def nested_control(child, resources):
        parent = [0xc0022000, 0x31100, 0x4000, 1, 0xc0023f01, 0x2000, 1, len(child)]
        ranges = [(0x2000, child), (0x4000, [0, 0]), *resources]
        data = bytearray(struct.pack("<4s4IQI", b"PS5S", 1, 1, 1, 1, base + 64, len(ranges)))
        for start, words in [(256, parent), (340, [1]), (328, [2])]:
            data += struct.pack(f"<QI{len(words)}I", base + start, len(words), *words)
        for low, words in ranges:
            data += struct.pack(f"<QI{len(words)}I", (1 << 32) + low, 4*len(words), *words)
        path.write_bytes(data + struct.pack("<I", zlib.crc32(data)))
        return run(path)[0]["control"]

    def table(opcode, address, count=1):
        return [0xc0030000 | (opcode << 8), address, 1, 0x80000000, count]

    child = [*table(0x63, 0x5000), 0xc000fe00, 0, *table(0x64, 0x6000),
             *table(0x9f, 0x7000, 2), *table(0x63, 0x8001),
             0xc0006400, 0, *table(0x63, 0x9000)]
    control = nested_control(child, [(0x6000, [0x400, 7]), (0x7000, [0x94, 0]),
                                     (0x7008, [0x95, 0]), (0x9000, [0x20c, 0])])
    assert control["diagnostic_only"] and not control["executed"] and not control["truncated"]
    pred, ib, missing, unknown, bad, cx, unaligned, short, sh, counts = control["events"]
    assert pred["captured"] and ib["predicated"]
    assert all(e["command_address"] == ib["address"] for e in control["events"][2:])
    assert missing["bank"] == "SH" and missing["reason"] == "missing_range"
    assert missing["fault_address"] == (1 << 32) + 0x5000 and missing["fault_bytes"] == 8
    assert unknown["kind"] == "unsupported_indirect_opcode" and unknown["packet_offset"] == 5
    assert unknown["opcode"] == 0xfe and unknown["header"] == child[5]
    assert bad["bank"] == "UC" and bad["reason"] == "unsupported_register" and bad["register"] == 0x400
    assert cx["bank"] == "CX" and cx["validated"] and cx["pairs"] == 2
    assert unaligned["reason"] == "unsupported_table" and short["reason"] == "invalid_table_size"
    assert sh["validated"] and sh["packet_offset"] == len(child)-5
    assert {"opcode": 0xfe, "count": 1} in counts["opcodes"]
    bounded = nested_control(table(0x63, 0x5000, 0x3fff)*3, [])
    assert bounded["truncated"] and any(e.get("reason") == "indirect_table_limit" for e in bounded["events"])

    compute = root / "compute"
    subprocess.run([fixture, compute, "compute"], check=True)
    inventory = run(compute)[0]["analysis"]
    assert inventory["finding_count"] == 0 and not inventory["executed"]
    dispatches = inventory["diagnostic_dispatches"]
    assert len(dispatches) == 2 and all(r["static_inputs_validated"] for r in dispatches)
    frame, summary = run(compute, root / "computed")
    assert summary["frames"] == 1 and frame["image"]["source"] == "display_memory"
    assert frame["image"]["registered_flip"]
    expected = bytearray(i % 256 for i in range(129*3*4))
    expected[::4], expected[2::4] = expected[2::4], expected[::4]
    assert frame["image"]["rgba_crc32"] == zlib.crc32(expected)
    fill = zlib.crc32(bytes([0x49, 0xa7, 0xbc, 0x03])*192)
    assert [w["crc32"] for w in frame["writes"]] == [zlib.crc32(struct.pack("<Q", 77)), fill, fill]
    def probe():
        row = json.loads(subprocess.check_output([replay, compute, "--probe-compute", "1"]))
        assert row["diagnostic_only"] and not row["stream_executed"]
        assert row["dispatches"] == 2 and row["barriers"] == 1
        assert row["requested_slot"] == 0 and not row["all_backing_bytes_zero"]
        return row
    assert probe()["writes"] == frame["writes"]
    triple = root / "triple"
    subprocess.run([fixture, triple, "triple"], check=True)
    ranged = run(triple, root / "ranged")[0]
    assert ranged["display"]["start"] == 4 and ranged["display"]["addresses"] == [
        0x200300000, 0x200400000, 0x200500000]
    assert ranged["image"] == frame["image"]
    index = triple / "stream.ps5gpu"
    body = index.read_bytes().rsplit(b"end ", 1)[0]
    for i, (old, new, error) in enumerate([
            (b" 4 3 ", b" 14 3 ", "invalid_display_registration"),
            (b" 4 3 ", b" 4 4294967295 ", "invalid_display_registration"),
            (str(0x200500000).encode(), str(0x200300000).encode(), "overlapping_display_buffers"),
            (b" 4 3 ", b" 7 3 ", "unproven_display_state"),
            (b" 4 3 ", b" 3 3 ", "unproven_display_state")]):
        changed = body.replace(old, new)
        assert changed != body
        index.write_bytes(changed + f"end 1 {zlib.crc32(changed)}\n".encode())
        assert run(triple, root / f"invalid-range-{i}", 1)[0]["reason"] == error
    pair = root / "pair"
    subprocess.run([fixture, pair, "pair"], check=True)
    initial, second, summary = run(pair, root / "paired")
    assert summary["frames"] == 2 and initial == frame
    assert second["sequence"] == 2 and second["image"]["registered_flip"]
    assert second["image"]["nonblack_pixels"] == 129*3
    assert second["image"]["rgba_crc32"] == zlib.crc32(bytes([0xbc, 0xa7, 0x49, 3])*129*3)
    assert second["writes"] == [
        dict(address=0x4000, bytes=8, crc32=zlib.crc32(struct.pack("<Q", 78))),
        dict(address=0x200400000, bytes=131072, crc32=zlib.crc32(bytes([0x49, 0xa7, 0xbc, 3])*32768))]
    blank = root / "blank"
    subprocess.run([fixture, blank, "blank"], check=True)
    first, reset, reused, summary = run(blank, root / "blank-out")
    assert first == frame and not reset["images"] and reused["image"] == second["image"]
    assert summary["frames"] == 2 and summary["blank_flips"] == 1
    for mode, reason in [("wrong-blank", "unmatched_blank_handle"), ("post-flip", "active_display_write"),
                         ("repeat", "active_display_slot"), ("changed", "changed_display_registration"),
                         ("active-write", "active_display_write"), ("other-queue", "missing_register")]:
        subprocess.run([fixture, root / mode, mode], check=True)
        out = root / (mode + "-frames")
        initial, failure = run(root / mode, out, 1)
        assert initial == frame and failure["index"] == 2 and failure["reason"] == reason, failure
        assert not (out / "frame-2.png").exists()

    restored = root / "restored"
    subprocess.run([fixture, restored, "restored"], check=True)
    late = run(restored, root / "late")[0]
    assert late["fresh_graphics"] and late["sequence"] == 18
    assert late["image"] == frame["image"] and late["writes"] == frame["writes"]
    index = restored / "stream.ps5gpu"
    body = index.read_bytes().split(b"end ")[0]
    for repeat in (0, 2):
        marker = b"fresh_graphics\n"
        changed = body.replace(marker, marker * repeat)
        index.write_bytes(changed + f"end 1 {zlib.crc32(changed)}\n".encode())
        reason = "unexpected_fresh_graphics" if repeat else "unproven_display_state"
        assert run(restored, root / f"bad-{repeat}", 1)[0]["reason"] == reason

    index = compute / "stream.ps5gpu"
    body = index.read_bytes().split(b"clock ")[0]
    index.write_bytes(body + f"end 1 {zlib.crc32(body)}\n".encode())
    assert run(compute, root / "missing-clock", 1)[0]["reason"] == "missing_release_timestamp"
    assert probe()["unavailable_timestamps"] == 1
    assert run(compute)[0]["analysis"]["findings"][0]["reason"] == "missing_release_timestamp"
