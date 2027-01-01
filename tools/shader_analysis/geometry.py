"""Match split registrations only against a fused program from the same PS5S."""
from collections import Counter
from pathlib import Path
import hashlib
import re
import struct
import subprocess


MISSING_FUSION = (
    "no verified fused registration in the same PS5S snapshot "
    "(need fused primitive header and code, RSRC1/RSRC2 including USER_SGPR, "
    "back user_data table counts if present, relocated ES 0xc8/0xc9 and GS 0x88/0x89 entries, "
    "S6 handoff and NOP padding)"
)


def check_fronts(args, shaders, read_small, max_shader, parse_probe):
    fronts = {s.digest: s for s in shaders if s.stage == "gs_front"}
    for expected, name in args.front_record:
        path = Path(name)
        if path.is_symlink() or not path.is_file():
            raise ValueError("Expected a regular front record file")
        record = read_small(path, 65536 + max_shader)
        if hashlib.sha256(record).hexdigest() != expected:
            raise ValueError("Original front record digest mismatch")
        header_size = int.from_bytes(record[64:68], "little")
        shader = fronts.get(hashlib.sha256(record[header_size:]).hexdigest())
        if shader is None:
            raise ValueError("No matching complete front allocation")
        if shader.checks:
            if shader.values["front"][0] != expected:
                raise ValueError("Conflicting front records")
            continue
        try:
            proc = subprocess.run([args.probe.resolve(), "--no-metal", "--front-record", shader.path],
                                  input=record, capture_output=True, timeout=args.timeout)
        except subprocess.TimeoutExpired as exc:
            raise ValueError("Front verification timed out") from exc
        if proc.returncode:
            raise ValueError("Rejected front record: " + proc.stderr.decode(errors="replace")[:350])
        proof, _, output = proc.stdout.decode().partition("\n")
        match = re.fullmatch(r"front (\d+) (\d+)", proof)
        if not match:
            raise ValueError("Missing front verification result")
        extent, pc = map(int, match.groups())
        parse_probe(output, [shader])
        if (not 0 < pc < extent < shader.size or pc % 4 or extent % 4 or
                shader.checks["decode"] != "ok" or
                any(v != "not_applicable" for k, v in shader.checks.items() if k != "decode")):
            raise ValueError("Invalid front verification result")
        shader.values["front"] = expected, extent, pc


def user_count(r2):
    return ((r2 >> 1) & 31) | ((r2 >> 22) & 32)


def allocations(data, spans, limit):
    # The resource descriptor bounds the decode even if a declared program
    # extent is wrong. Only the native verifier can promote it to a link.
    rows = []
    for address, (size, pos) in spans.items():
        if size < 96 or data[pos:pos+8] != struct.pack("<II", 0x34333231, 24):
            continue
        stage = data[pos+90]
        if stage not in (4, 6):
            continue
        code, = struct.unpack_from("<Q", data, pos+16)
        if (code == address or code not in spans or not 0 < spans[code][0] <= limit
                or spans[code][0] % 4 or size > 65536):
            raise ValueError("Missing or incomplete geometry resource")
        extent, start = spans[code]
        rows.append(("gs_front" if stage == 4 else "gs_back", "", memoryview(data)[start:start+extent],
                     "submission", pos, start))
    return rows


def verify(data, spans, rows, args, shader, parse_probe):
    # Snapshot offsets, not shader IDs, identify registrations. Even identical
    # code allocations may have different headers or several possible owners.
    headers = {pos: (address, size) for address, (size, pos) in spans.items()}

    def resource(row):
        _, _, code, _, pos, _ = row
        address, size = headers[pos]
        return struct.pack("<IQII", pos, address, size, len(code)) + data[pos:pos+size] + code

    halves = [r for r in rows if r[0] in ("gs_front", "gs_back")]
    if not halves or args.inventory_only:
        return []
    if not args.probe.is_file():
        raise ValueError("A shader probe is required for geometry verification")
    # Repeated header references must not expand one snapshot without bound.
    if sum(len(r[2]) + headers[r[4]][1] for r in halves) > 4 << 20:
        raise ValueError("Geometry verification exceeds the PS5S resource limit")
    payload = b"".join(map(resource, halves))
    results = []
    for row in rows:
        stage, _, code, _, pos, _ = row
        if stage != "primitive":
            continue
        address, _ = headers[pos]
        sh = pos + struct.unpack_from("<Q", data, pos+32)[0] - address
        # A standalone primitive without a back program register is not a witness.
        if not any(struct.unpack_from("<I", data, sh+8*i)[0] in (0x88, 0x89) for i in range(data[pos+92])):
            continue
        request = struct.pack("<I", len(halves)) + resource(row) + payload
        try:
            proc = subprocess.run([str(args.probe.resolve()), "--no-metal", "--geometry"],
                                  input=request, capture_output=True, timeout=args.timeout)
        except subprocess.TimeoutExpired as exc:
            raise ValueError("Geometry verification timed out") from exc
        if proc.returncode:
            raise ValueError("Geometry verification failed")
        line, _, output = proc.stdout.decode().partition("\n")
        if line.startswith("unproven ") and not output:
            reason = re.sub(r" raw word 0x[0-9a-fA-F]+", "", line[9:])
            results.append((pos, None, None, reason))
            continue
        front, back, offset, blocks, r1, r2, *trace = map(int, line.split())
        # Older probes provide only the six original proof fields.
        if trace and (len(trace) != 5 or not 0 < trace[-1] <= offset or trace[-1] % 4):
            raise ValueError("Invalid geometry resource trace")
        if (not any(r[4] == front and r[0] == "gs_front" for r in halves)
                or not any(r[4] == back and r[0] == "gs_back" for r in halves)
                or not 0 < offset < len(code) or offset % 256 or blocks < 1):
            raise ValueError("Invalid geometry verification result")
        linked = shader("gs_linked", "gs_linked", "", len(code), Path("gs_linked"))
        parse_probe(output, [linked])
        results.append((pos, (front, back, offset, blocks, r1, r2, *trace), linked, ""))
    if not results:
        missing = [stage for stage in ("gs_front", "gs_back") if not any(r[0] == stage for r in halves)]
        detail = MISSING_FUSION
        if missing:
            detail += " | missing " + missing[0] + " registration"
        results.append((None, None, None, detail))
    return results


def report(root, records, proofs, write_csv, event_fields, inventory_only):
    by_pos = {(r[0], r[9]): r[2] for r in records if r[6] == "submission"}
    links, errors, matched, reasons = [], [], set(), {}
    checks = {phase: Counter() for phase in ("decode", "ir32", "ir64")}
    for tag, results in proofs.items():
        for pos, evidence, linked, reason in results:
            if not evidence:
                reasons.setdefault(tag, set()).add(reason)
                continue
            front, back, offset, blocks, r1, r2, *trace = evidence
            fields = [""] * 8
            if trace:
                f1, f2, b1, b2, transfer = trace
                fields = [hex(f1), hex(f2), user_count(f2), hex(b1), hex(b2), user_count(b2),
                          transfer, offset-transfer]
            matched.update(((tag, front), (tag, back)))
            sid = f"gs_linked-{len(links)+1:06}"
            for phase, counts in checks.items():
                counts[linked.checks[phase]] += 1
            links.append((tag, sid, pos, by_pos[tag, pos], front, by_pos[tag, front], back,
                          by_pos[tag, back], 0, offset, blocks, hex(r1), hex(r2),
                          *(linked.checks[p] for p in checks),
                          *(linked.values.get(p, "") for p in checks), user_count(r2), *fields))
            errors.extend((sid, *event[1:]) for event in linked.errors)
    halves = []
    for tag, _, sid, stage, _, _, layout, h, _, pos, _ in records:
        if stage not in ("gs_front", "gs_back"):
            continue
        if (tag, pos) in matched:
            continue
        detail = "inventory only" if inventory_only else MISSING_FUSION
        if not inventory_only and layout != "submission":
            detail += " | missing PS5S gs_front and gs_back registrations"
        if layout == "submission" and tag in reasons:
            detail = " | ".join(sorted(reasons[tag]))
        halves.append((tag, sid, stage, layout, h, pos, detail))
    write_csv(root, "geometry_links.csv", ("source", "link_id", "fused_header_offset", "fused_shader_id",
              "front_header_offset", "front_shader_id", "back_header_offset", "back_shader_id",
              "entry_bytes", "back_entry_bytes", "cfg_blocks", "rsrc1", "rsrc2", "decode", "ir32",
              "ir64", "instructions", "ir32_blocks", "ir64_blocks", "user_sgprs",
              "front_rsrc1", "front_rsrc2", "front_user_sgprs", "back_rsrc1", "back_rsrc2",
              "back_user_sgprs", "handoff_bytes", "padding_bytes"), links)
    write_csv(root, "geometry_unlinked.csv", ("source", "shader_id", "stage", "layout",
              "eboot_header_offset", "submission_header_offset", "detail"), halves)
    write_csv(root, "geometry_failures.csv", event_fields, errors)
    return dict(half_allocations=len(matched)+len(halves), linked_programs=len(links),
                unlinked_allocations=len(halves), linked_errors=len(errors),
                programs_with_failures=len({r[0] for r in errors}),
                checks=checks)
