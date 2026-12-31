"""Private, single-dispatch compute requests. Never join by shader digest."""
import hashlib
import re


def unpack(data, gpu):
    body = memoryview(data)[40:]
    if data[:8] != b"PS5C\1\0\0\0" or data[8:40] != hashlib.sha256(body).digest():
        raise ValueError("Invalid or stale compute request")
    meta, _, _, resources = gpu.decode(body)
    if meta["origin"] != 2 or not 2 <= len(resources) <= 18 or len(resources) % 2:
        raise ValueError("Missing compute caller")
    # Keep absolute file offsets for the ordinary relocated PS5S reader.
    return [(lo, hi, pos+40) for lo, hi, pos in resources]


def validate(fields):
    if (len(fields) != 7 or fields[0] not in ("ir32", "ir64") or
            not re.fullmatch("[0-9a-f]{64}", fields[6]) or
            not all(x.isdecimal() and int(x) <= top for x, top in
                    zip(fields[1:6], (65532, 104, 14, 104, 65536))) or
            any(int(x) % 2 for x in fields[2:5]) or int(fields[1]) % 4 or
            not int(fields[5]) or int(fields[5]) % 4):
        raise ValueError("Invalid compute call evidence")


def report(root, shaders, write_csv):
    rows = []
    for shader in shaders:
        if shader.stage != "compute":
            continue
        for phase, pc, *target in shader.values.get("compute_calls", ()):
            rows.append((shader.id, shader.digest, shader.dispatch_digest, phase, pc, "request", *target))
        for event in shader.errors:
            if event[3] == "unresolved_call_target":
                reason = "no_dispatch"
                if shader.path.suffix == ".ps5c":
                    reason = ("missing_target_allocation" if "(missing_target_allocation)" in event[-1]
                              else "unproven_user_pair")
                rows.append((shader.id, shader.digest, shader.dispatch_digest, event[2], event[4], reason, "", "", "", "", ""))
    write_csv(root, "compute_calls.csv", ("shader_id", "sha256", "dispatch_sha256", "phase", "pc_bytes", "evidence",
              "source_sgpr", "user_sgpr", "link_sgpr", "callee_bytes", "callee_sha256"), rows)
