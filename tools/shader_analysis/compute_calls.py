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


# Only inspect the operand fields at a decoder-confirmed unresolved call.
# The raw register number does not establish user-data provenance.
def raw_operands(shader, pc):
    if not pc.isdecimal() or int(pc) % 4 or int(pc) + 4 > shader.size:
        return "", ""
    with shader.path.open("rb") as stream:
        stream.seek(int(pc))
        word = int.from_bytes(stream.read(4), "little")
    source, link = word & 255, (word >> 16) & 127
    if word & 0xff80ff00 != 0xbe802100 or max(source, link) > 104 or source % 2 or link % 2:
        return "", ""
    return source, link


# The request reader has verified the caller before the linker emits these.
FAILURE = re.compile(
    r"\((invalid_target|missing_target_allocation|invalid_return_extent|invalid_return_path|"
    r"backward_branch|unsupported_callee|callee_clobbers_source) pc=(\d+) source=(\d+) user=(\d+) link=(\d+)\)$")


def report(root, shaders, write_csv):
    rows = []
    for shader in shaders:
        if shader.stage != "compute":
            continue
        identity = shader.id, shader.digest, shader.dispatch_digest
        for phase, pc, *target in shader.values.get("compute_calls", ()):
            rows.append((*identity, phase, pc, "request", *target, "proven", "linked", shader.checks[phase]))
        for event in shader.errors:
            phase, category, pc = event[2:5]
            if phase not in ("ir32", "ir64"):
                continue
            proof = FAILURE.search(event[-1]) if shader.dispatch_digest else None
            if proof:
                reason, pc, source, user, link = proof.groups()
                rows.append((*identity, phase, pc, reason, source, user, link, "", "",
                             "proven", reason, "failed"))
            elif category == "unresolved_call_target":
                if shader.dispatch_digest:
                    reason = "unproven_user_pair"
                    source = link = ""
                else:
                    reason = "no_dispatch"
                    source, link = raw_operands(shader, pc)
                rows.append((*identity, phase, pc, reason, source, "", link, "", "",
                             "unproven" if shader.dispatch_digest else "missing_caller_registration",
                             "not_checked", "failed"))
    write_csv(root, "compute_calls.csv", ("shader_id", "sha256", "dispatch_sha256", "phase", "pc_bytes", "evidence",
              "source_sgpr", "user_sgpr", "link_sgpr", "callee_bytes", "callee_sha256",
              "source_status", "callee_status", "ir_status"), rows)
