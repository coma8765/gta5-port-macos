#!/usr/bin/env python3
"""Offline PS5 shader inventory using the project's extractor, AnyPS5 frontend and direct Metal translators.

Inputs may be an explicit .ffpfsc image, eboot.bin or .ps5s resource snapshot,
a .ps5c compute request,
directories of shaders, supported UE4 v9 .pak files, a
GlobalShaderCache-SF_PS5.bin, or stage-labelled RDNA files (pixel-*.bin,
primitive-*.bin, vertex-*.bin and compute-*.bin). No guest code is run.
"""
from __future__ import annotations

import argparse
from collections import Counter, defaultdict
import csv
from dataclasses import dataclass, field
import hashlib
import importlib.util
import json
import io
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
DEFAULT_PROBE = HERE.parent / "build-shaders/shader_probe"
PIN = "7251c7a862859da6026950850db2287ae027ba14"
STAGES = ("pixel", "primitive", "vertex", "compute", "gs_front", "gs_back")
CACHE = "globalshadercache-sf_ps5.bin"
CHECKS = ("decode", "ir32", "ir64", "direct_msl", "metal")
MAX_SHADER = 524288
MAX_CACHE = 128 << 20
NO_PROBE = "No shader_probe found. Build the companion helper or pass --probe. Image or eboot extraction also needs it."
EVENT_FIELDS = ("shader_id", "stage", "phase", "category", "pc_bytes", "opcode",
                "family", "operands", "direct_source_mentions_opcode", "detail")
sys.dont_write_bytecode = True


def tidy(text):
    return " ".join(str(text).split())[:400]


def cell(value):
    # Quote formula-like filenames or diagnostics in spreadsheet applications.
    if isinstance(value, str) and value.lstrip().startswith(("=", "+", "-", "@")):
        return "'" + value
    return value


def write_csv(root, name, header, rows):
    with (root / name).open("x", newline="", encoding="utf-8") as stream:
        writer = csv.writer(stream, lineterminator="\n")
        writer.writerow(header)
        for row in rows:
            writer.writerow([cell(item) for item in row])


def load_extractor(repo):
    path = repo / "tools/extract_graphics.py" if repo else HERE / "extract_graphics.py"
    if not path.is_file():
        raise ValueError("Missing extract_graphics.py. Supply --repo pointing to a trusted emulator checkout.")
    return load_module(path)


def load_module(path):
    spec = importlib.util.spec_from_file_location(path.stem, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


compute_calls = load_module(HERE / "shader_analysis/compute_calls.py")


def file_kind(path):
    low = path.name.lower()
    if low == CACHE:
        return "cache"
    if low.endswith(".pak"):
        return "pak"
    if path.suffix.lower() in (".bin", ".rdna"):
        for stage in STAGES:
            if low.startswith((stage + "-", stage + "_", stage + ".")):
                return stage
    return ""


def candidates(inputs, forced_stage):
    seen = set()
    for idx, path in enumerate(inputs, 1):
        if path.is_symlink():
            raise ValueError(f"Refusing a symlink as an input: {path}")
        if path.is_dir():
            if forced_stage:
                raise ValueError("--stage requires explicit raw shader files, not a directory")
            def onerror(error):
                raise error
            for root, children, files in os.walk(path, onerror=onerror):
                # --out may be inside the input tree. Never re-read our own allocations.
                children[:] = sorted(d for d in children
                                     if d != ".git" and not d.startswith(".shader-analysis-")
                                     and not (Path(root) / d).is_symlink())
                for name in sorted(files):
                    p = Path(root) / name
                    kind = file_kind(p)
                    if not kind or p.is_symlink() or not p.is_file():
                        continue
                    absolute = p.resolve()
                    if absolute not in seen:
                        seen.add(absolute)
                        yield f"{idx}/{p.relative_to(path).as_posix()}", p, kind
        elif path.is_file():
            kind = file_kind(path)
            if path.name == "eboot.bin" or path.suffix.lower() == ".ffpfsc":
                kind = "embedded"
            elif path.suffix.lower() in (".ps5s", ".ps5c"):
                kind = "submission"
            if forced_stage:
                if kind in ("pak", "cache", "embedded", "submission") or path.name.lower() == "eboot.bin":
                    raise ValueError("--stage is for raw RDNA shader files only")
                kind = forced_stage
            if path.resolve() not in seen:
                seen.add(path.resolve())
                yield f"{idx}/{path.name}", path, kind
        else:
            raise ValueError(f"Missing input file or directory: {path}")


def read_small(path, limit):
    if not 0 < path.stat().st_size <= limit:
        raise ValueError(f"Invalid file length, expected 1 to {limit} bytes")
    with path.open("rb") as stream:
        data = stream.read(limit + 1)
    if not 0 < len(data) <= limit:
        raise ValueError("Input changed or exceeded the size limit")
    return data


@dataclass
class Shader:
    id: str
    stage: str
    digest: str
    size: int
    path: Path
    refs: int = 0
    checks: dict = field(default_factory=dict)
    values: dict = field(default_factory=dict)
    errors: list = field(default_factory=list)
    forms: Counter = field(default_factory=Counter)
    dispatch_digest: str = ""


def embedded(path, args):
    """Consume only named or structurally paired shader allocations from the project reader."""
    try:
        result = subprocess.run([str(args.probe.resolve()), "--embedded", str(path.resolve())],
                                stdin=subprocess.DEVNULL, capture_output=True, timeout=args.timeout)
    except subprocess.TimeoutExpired as exc:
        raise ValueError("Embedded shader extraction timed out") from exc
    if result.returncode:
        raise ValueError(tidy(result.stderr.decode(errors="replace")) or "Embedded shader extraction failed")
    stream = io.BytesIO(result.stdout)
    while line := stream.readline(160):
        stage, layout, header, code, size = line.decode("ascii").split()
        if (stage not in STAGES
                or layout not in ("embedded_elf", "paired_tables", "inline_program")
                or not 0 < int(size) <= MAX_SHADER or not header.isdigit() or not code.isdigit()):
            raise ValueError("Invalid embedded allocation descriptor")
        payload = stream.read(int(size))
        if len(payload) != int(size):
            raise ValueError("Truncated embedded allocation")
        yield stage, "", payload, layout, int(header), int(code)


def submission(path, args, tag, proofs, request=None, draws=None):
    """Use only exact relocated header/code resource pairs in a verified PS5S snapshot."""
    gpu = load_module(HERE / "analyze_gpu_submission.py")
    data = request or read_small(path, gpu.MAX_BYTES)
    resources = compute_calls.unpack(data, gpu) if request else gpu.decode(data)[3]
    spans = {lo: (hi-lo, pos) for lo, hi, pos in resources}
    if request:
        yield from submission_programs(data, spans, resources)
        return
    geometry = load_module(HERE / "shader_analysis/geometry.py")
    halves = geometry.allocations(data, spans, MAX_SHADER)
    try:
        rows = submission_programs(data, spans)
        if halves:
            rows = sorted(rows + halves, key=lambda r: r[4])
            proofs[tag] = geometry.verify(data, spans, rows, args, Shader, parse_probe)
    except (ValueError, OSError) as exc:
        # A rejected primitive registration must not hide independent halves.
        # Preserve the source error and never treat it as a successful link.
        proofs[tag] = [(None, None, None, tidy(exc))]
        yield from halves
        raise
    yield from rows
    if draws is not None:
        draws.append((data, resources, rows))


def submission_programs(data, spans, resources=None):
    request = resources is not None
    stages = (("compute", 0x20c), ("pixel", 8), ("primitive", 0xc8))
    rows = []
    for index, (address, (size, pos)) in enumerate(spans.items()):
        if request and index % 2:
            continue
        if size < 96 or data[pos:pos+8] != struct.pack("<II", 0x34333231, 24):
            if request:
                raise ValueError("Missing compute program header")
            continue
        stage, count = data[pos+90], data[pos+92]
        length, n = struct.unpack_from("<II", data, pos+64)
        code, = struct.unpack_from("<Q", data, pos+16)
        sh, = struct.unpack_from("<Q", data, pos+32)
        if request and (stage or code != resources[index+1][0] or n > 65536):
            raise ValueError("Mismatched compute allocation")
        offset = sh - address
        if stage in (4, 6):
            continue
        if (stage >= len(stages) or not address or address % 8 or length != size or size % 8
                or size > 65536 or not code or code % 256 or code >= 1 << 48
                or not 0 < n <= MAX_SHADER or n % (4 if request else 16) or count < 2 or offset % 4
                or not 96 <= offset <= size - count*8):
            raise ValueError("Invalid captured shader header")
        name, reg = stages[stage]
        pairs = list(struct.iter_unpack("<II", data[pos+offset:pos+offset+8*count]))
        matches = [i for i, (r, _) in enumerate(pairs) if r in (reg, reg+1)]
        if (len(matches) != 2 or matches[1] != matches[0]+1
                or pairs[matches[0]] != (reg, (code >> 8) & 0xffffffff)
                or pairs[matches[1]][0] != reg+1 or pairs[matches[1]][1] & 255 != code >> 40):
            raise ValueError("Captured shader register pair does not match its code address")
        if code not in spans or spans[code][0] != n:
            raise ValueError("Missing or incomplete captured shader code")
        start = spans[code][1]
        body = memoryview(data)[start:start+n]
        if request and index:
            continue  # A callee ends at its verified return.
        if not any(word == 0xbf810000 for word, in struct.iter_unpack("<I", body)):
            raise ValueError("Missing captured shader end marker")
        rows.append((name, "", body, "compute_request" if request else "submission", pos, start))
    return rows


def discover(args, folder, proofs):
    shaders, sources, records = {}, [], []
    extractor = unpack = None
    for tag, path, kind in candidates(args.inputs, args.stage):
        before = len(records)
        note = ""
        request = None
        draws = []
        try:
            if kind == "embedded":
                if not args.probe.is_file() or not os.access(args.probe, os.X_OK):
                    raise ValueError(NO_PROBE)
                items = embedded(path, args)
            elif kind == "submission":
                if path.suffix.lower() == ".ps5c":
                    request = read_small(path, (4 << 20) + 40)
                items = submission(path, args, tag, proofs, request, draws if args.pixel_draws else None)
            elif kind in ("pak", "cache"):
                if extractor is None:
                    extractor = load_extractor(args.repo)
                if unpack is None:
                    unpack = extractor.lz4_decoder()
                data = extractor.read_cache(path) if kind == "pak" else read_small(path, MAX_CACHE)
                # Older --repo checkouts expose only graphics stages.
                options = {"include_compute": True} if 0 in extractor.STAGES else {}
                items = ((extractor.STAGES[s], pos, payload, "global_cache", "", "")
                         for s, pos, _, payload in extractor.records(data, unpack, **options))
            elif kind in STAGES:
                items = [(kind, "", read_small(path, MAX_SHADER), "raw", "", "")]
            else:
                raise ValueError("Unrecognized file. Supply a supported archive or label a raw shader with --stage.")
            for stage, offset, code, layout, header_pos, code_pos in items:
                if not 0 < len(code) <= MAX_SHADER or len(code) % 4:
                    raise ValueError("Shader must contain 1 to 131072 complete 32-bit words")
                digest = hashlib.sha256(code).hexdigest()
                dispatch = request[8:40].hex() if request else ""
                key = stage, digest, dispatch
                if key not in shaders:
                    sid = f"{stage}-{len(shaders)+1:06}"
                    dest = folder / (sid + (".ps5c" if request else ".bin"))
                    if not args.inventory_only:
                        dest.write_bytes(request or code)
                    shaders[key] = Shader(sid, stage, digest, len(code), dest, dispatch_digest=dispatch)
                shader = shaders[key]
                shader.refs += 1
                positions = (("", "", header_pos, code_pos) if kind == "submission" else
                             (header_pos, code_pos, "", ""))
                records.append((tag, offset, shader.id, stage, len(code), digest, layout, *positions))
            if draws:
                pixel = load_module(HERE / "shader_analysis/pixel_draws.py")
                batch, note = pixel.contexts(*draws.pop(), args, Shader, parse_probe, len(shaders)+1)
                for shader, header, pos, word in batch:
                    shaders[("pixel", shader.digest, tag, word)] = shader
                    records.append((tag, "", shader.id, "pixel", shader.size, shader.digest,
                                    f"pixel_draw_word_{word}", "", "", header, pos))
            if len(records) == before:
                note = "No recognized shader records"
        except (ValueError, OSError, ImportError, struct.error, KeyError, AttributeError) as exc:
            note = tidy(exc)
        sources.append((tag, kind or "unknown", len(records)-before, "error" if note else "ok", note))
    return list(shaders.values()), sources, records


def classify(phase, op, mentioned, detail):
    """Conservative categories. An opcode at a failure PC alone is not an opcode failure."""
    reason = detail.lower()
    if phase == "metal":
        return "metal_compilation"
    if (phase in ("ir32", "ir64") and op == "SSwappcB64" and
            "computed/data-dependent s_swappc_b64 call target" in reason and
            "not statically resolvable" in reason):
        return "unresolved_call_target"
    if re.search(r"unsupported (?:[\w-]+ ){0,4}(?:operand|modifier)\b|invalid operand kind", reason):
        return "unsupported_operand"
    if phase == "decode":
        if ("unknown rdna instruction family" in reason or "unsupported rdna instruction" in reason
                or "unsupported operation" in reason or "opcode" in reason and "unsupported" in reason
                or op in ("Unsupported", "Invalid", "Unknown") or op.isdigit()):
            return "decoder_opcode"
        return "decode_error"
    if phase == "direct_msl":
        if op and mentioned == "no":
            return "direct_unlisted_opcode"
        return "direct_translation"
    if "unsupported opcode" in reason or "unsupported instruction" in reason:
        return "ir_instruction"
    return "ir_translation"


def parse_probe(stdout, batch):
    """Check the line protocol before committing a batch. Retry corrupt batches by division."""
    lookup = {s.path.name: s for s in batch}
    rows = defaultdict(list)
    complete = set()
    for line in stdout.splitlines():
        parts = line.split("\t")
        if len(parts) < 2 or parts[1] not in lookup or parts[1] in complete:
            raise ValueError("unexpected shader probe output")
        kind, name, *fields = parts
        if kind == "END" and not fields:
            complete.add(name)
        elif kind == "B" and len(fields) == 2 and lookup[name].stage == "pixel":
            if not all(n.isdigit() and int(n) <= limit for n, limit in zip(fields, (32, 16))):
                raise ValueError("Invalid pixel binding requirements")
            rows[name].append((kind, fields))
        elif kind == "C" and lookup[name].path.suffix == ".ps5c":
            compute_calls.validate(fields)
            rows[name].append((kind, fields))
        elif kind == "I" and len(fields) == 4:
            if not fields[3].isdigit() or int(fields[3]) < 1:
                raise ValueError("invalid instruction count")
            rows[name].append((kind, fields))
        elif kind == "R" and len(fields) == 8 and fields[0] in CHECKS:
            if fields[1] not in ("ok", "failed", "unavailable", "skipped", "not_applicable"):
                raise ValueError("invalid check status")
            rows[name].append((kind, fields))
        else:
            raise ValueError("invalid shader probe response")
    if complete != set(lookup):
        raise ValueError("incomplete shader probe response")
    staged = {}
    for name, shader in lookup.items():
        checks, values, events, forms = {}, {}, [], Counter()
        for kind, fields in rows[name]:
            if kind == "B":
                if "user_words" in values:
                    raise ValueError("Duplicate pixel binding requirements")
                values["user_words"], values["volume_textures"] = map(int, fields)
                continue
            if kind == "C":
                values.setdefault("compute_calls", []).append(fields)
                continue
            if kind == "I":
                family, op, shape, quantity = fields
                forms[(family, op, shape)] += int(quantity)
                continue
            phase, status, pc, op, family, shape, mentioned, detail = fields
            if phase in checks and (status != "failed" or checks[phase] != "failed"):
                raise ValueError("duplicate probe status")
            checks[phase] = status
            if status == "ok":
                values[phase] = detail
            if status == "failed":
                category = classify(phase, op, mentioned, detail)
                # Retain the error family and PC without copying undecoded guest words.
                detail = re.sub(r" raw word 0x[0-9a-fA-F]+", "", detail)
                events.append((shader.id, shader.stage, phase, category, pc, op, family, shape,
                               mentioned, tidy(detail)))
        if checks.get("decode") == "ok":
            if not all(c in checks for c in ("ir32", "ir64", "direct_msl")):
                raise ValueError("missing translation result")
            if checks["direct_msl"] == "ok" and "metal" not in checks:
                raise ValueError("missing Metal status")
            if not forms or int(values["decode"]) != sum(forms.values()):
                raise ValueError("shader count mismatch")
        elif checks.get("decode") != "failed":
            raise ValueError("missing decoder result")
        staged[name] = checks, values, events, forms
    for name, (checks, values, events, forms) in staged.items():
        s = lookup[name]
        s.checks = {p: checks.get(p, "blocked") for p in CHECKS}
        s.values, s.errors, s.forms = values, events, forms


def run_batch(batch, args):
    try:
        proc = subprocess.run([str(args.probe.resolve()), "--no-metal" if args.no_metal else "--metal",
                               *(str(s.path) for s in batch)], stdin=subprocess.DEVNULL,
                              capture_output=True, text=True, errors="replace", timeout=args.timeout)
        if proc.returncode:
            raise ValueError(f"probe exit {proc.returncode}: {tidy(proc.stderr.splitlines()[0] if proc.stderr else '')}")
        parse_probe(proc.stdout, batch)
        return
    except (subprocess.TimeoutExpired, ValueError) as e:
        message = "probe timed out" if isinstance(e, subprocess.TimeoutExpired) else str(e)
    if len(batch) > 1:
        cut = len(batch)//2
        run_batch(batch[:cut], args)
        run_batch(batch[cut:], args)
    else:
        s = batch[0]
        s.checks = dict.fromkeys(CHECKS, "probe_error")
        s.errors = [(s.id, s.stage, "probe", "probe_error", "", "", "", "", "", message)]


def analyze(args, shaders):
    if args.inventory_only:
        for s in shaders:
            s.checks = dict.fromkeys(CHECKS, "skipped")
        return
    if not args.probe.is_file() or not os.access(args.probe, os.X_OK):
        raise ValueError(NO_PROBE)
    if getattr(args, "front_record", None):
        geometry = load_module(HERE / "shader_analysis/geometry.py")
        geometry.check_fronts(args, shaders, read_small, MAX_SHADER, parse_probe)
    shaders = [s for s in shaders if not s.checks]  # Skip contexts already checked separately.
    for base in range(0, len(shaders), args.batch_size):
        part = shaders[base:base+args.batch_size]
        run_batch(part, args)
        if not args.quiet:
            print(f"Checked {base+len(part):,}/{len(shaders):,} analysis contexts", file=sys.stderr)


def file_hash(path):
    h = hashlib.sha256()
    with path.open("rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def write_report(root, args, shaders, sources, records, proofs):
    write_csv(root, "sources.csv", ("source", "type", "records", "status", "detail"), sources)
    write_csv(root, "records.csv", ("source", "cache_record_offset", "shader_id", "stage",
                                    "bytes", "sha256", "layout", "eboot_header_offset", "eboot_code_offset",
                                    "submission_header_offset", "submission_code_offset"), records)
    write_csv(root, "shaders.csv", ("shader_id", "stage", "sha256", "bytes", "records",
              *CHECKS, "instructions", "ir32_blocks", "ir64_blocks", "export_mode", "user_words", "volume_textures"),
              ((s.id, s.stage, s.digest, s.size, s.refs, *(s.checks[c] for c in CHECKS),
                *(s.values.get(c, "") for c in ("decode", "ir32", "ir64", "direct_msl",
                                               "user_words", "volume_textures"))) for s in shaders))

    if getattr(args, "front_record", None):
        write_csv(root, "geometry_fronts.csv", ("shader_id", "record_sha256", "executable_bytes",
                  "handoff_pc_bytes"), ((s.id, *s.values["front"]) for s in shaders if "front" in s.values))
    compute_calls.report(root, shaders, write_csv)
    counted = set()
    totals, affected, record_totals = Counter(), Counter(), Counter()
    for s in shaders:
        allocation = s.stage, s.digest
        for form, n in s.forms.items():
            k = (s.stage, *form)
            if allocation not in counted:
                totals[k] += n
                affected[k] += 1
            record_totals[k] += n * s.refs
        if s.forms:
            counted.add(allocation)
    allocations = {(s.stage, s.digest) for s in shaders}
    write_csv(root, "instructions.csv", ("stage", "family", "opcode", "operands",
              "unique_shader_sites", "affected_unique_shaders", "sites_including_duplicates"),
              ((*k, n, affected[k], record_totals[k]) for k, n in totals.most_common()))
    events = [e for s in shaders for e in s.errors]
    views = {
        "unsupported_instructions": [e for e in events if e[3] in ("decoder_opcode", "ir_instruction")],
        "unsupported_operands": [e for e in events if e[3] == "unsupported_operand"],
        "translation_failures": [e for e in events if e[2] in ("decode", "ir32", "ir64", "direct_msl")],
        "metal_compilation_failures": [e for e in events if e[2] == "metal"],
        "direct_opcode_candidates": [e for e in events if e[3] == "direct_unlisted_opcode"],
        "probe_errors": [e for e in events if e[2] == "probe"],
    }
    for name, lines in views.items():
        write_csv(root, name+".csv", EVENT_FIELDS, lines)

    by_id = {s.id: s for s in shaders}

    def distinct(ids):
        return len({(by_id[s].stage, by_id[s].digest) for s in ids})

    grouped = defaultdict(set)
    opcode_groups, opcode_forms = defaultdict(set), defaultdict(set)
    for sid, stage, phase, category, pc, op, fam, operands, _, detail in events:
        if phase == "probe":
            continue
        reason = re.sub(r" (at byte|at program counter|pc=)\s*(?:0x[\da-f]+|\d+)", "", detail, flags=re.I)
        grouped[(stage, phase, category, fam, op, operands, reason)].add(sid)
        if op:
            key = (stage, phase, category, fam, op)
            opcode_groups[key].add(sid)
            opcode_forms[key].add(operands)
    write_csv(root, "rejected_opcodes.csv", ("stage", "phase", "category", "family", "opcode",
              "operand_forms", "affected_unique_shaders", "affected_records", "example_shader"),
              ((*k, len(opcode_forms[k]), distinct(ids), sum(by_id[s].refs for s in ids), min(ids))
               for k, ids in sorted(opcode_groups.items(), key=lambda p: (-len(p[1]), p[0]))))
    write_csv(root, "rejected_forms.csv", ("stage", "phase", "category", "family", "opcode",
              "operands", "reason", "affected_unique_shaders", "affected_records", "example_shader"),
              ((*k, distinct(ids), sum(by_id[s].refs for s in ids), min(ids))
               for k, ids in sorted(grouped.items(), key=lambda p: (-len(p[1]), p[0]))))

    states = {c: dict(Counter(s.checks[c] for s in shaders)) for c in CHECKS}
    source_errors = sum(r[3] == "error" for r in sources)
    no_device = states["metal"].get("unavailable", 0)
    incomplete = bool(not shaders or source_errors or views["probe_errors"] or no_device)
    report = dict(
        schema_version=1, mode="inventory_only" if args.inventory_only else "static",
        game_executed=False, draw_executed=False, anyps5_revision=None if args.inventory_only else PIN,
        probe_sha256=None if args.inventory_only or not shaders else file_hash(args.probe),
        status="no_inputs" if not shaders else "partial" if incomplete else "complete",
        sources=len(sources), source_errors=source_errors, records=len(records),
        unique_shaders=len(allocations), duplicate_records=len(records)-len(allocations),
        analysis_contexts=len(shaders),
        stages=dict(Counter(stage for stage, _ in allocations)),
        decoded_instructions=sum(totals.values()), decoded_instruction_forms=len(totals),
        rejection_signatures=len(grouped), rejection_opcode_groups=len(opcode_groups),
        checks=states, report_rows={k:len(rows) for k,rows in views.items()},
        shaders_requiring_volume_binding=sum(bool(s.values.get("volume_textures")) for s in shaders),
        unique_shaders_with_failures=distinct(e[0] for e in events if e[2] != "probe"),
        limitations=[
            "Discovery covers recognized raw files, PS5S resource pairs, PS5C compute requests, UE4 v9 global caches, embedded AMDGPU ELF and supported AGC tables or inline records. Other layouts and runtime shaders can be missed.",
            "Identity is (stage, SHA-256 of allocation bytes). Each distinct compute request is checked separately.",
            "IR uses default inputs for both wave sizes except for verified compute requests and linked geometry. Primitive is tested as vertex with user-data base 8. The separate direct MSL path tests pixel and vertex shaders only.",
            "Split geometry halves are decoded separately. Linked IR requires a matching fused registration in the same PS5S snapshot.",
            "Archive replay requires initialized user words. 3D sampling requires a complete linear RGBA8Unorm volume and a supported sampler. Function creation alone does not verify bindings.",
            "Each backend may stop at its first failure per shader. Diagnostic views overlap. Source-mention hints are candidates, not proven opcode failures.",
            "Blocked means an earlier phase failed. Unavailable means no Metal device. A compiled function does not verify rendering."
        ])
    if any(s.stage in ("gs_front", "gs_back") for s in shaders):
        geometry = load_module(HERE / "shader_analysis/geometry.py")
        report["geometry"] = geometry.report(root, records, proofs, write_csv, EVENT_FIELDS, args.inventory_only)
        report["limitations"].append(
            "Geometry links require a matching fused PS5S registration. Linked IR uses the primitive "
            "profile with merged user SGPR count. Allocation checks count the captured primitive separately.")
    if args.live_index:
        live = load_module(HERE / "shader_analysis/live_index.py")
        try:
            hits, coverage = live.audit(args.live_index, shaders)
        except (KeyError, TypeError, AttributeError, ValueError, struct.error, OSError) as exc:
            raise ValueError(f"Cannot verify prepared live index: {exc}") from exc
        report["live_index"] = coverage
        report["limitations"].append(
            "Recorded matches use complete stage allocation hashes. No runtime keys, fresh compilation, "
            "pipeline creation or rendered pixels are verified. Unobserved shaders have unknown coverage.")
        write_csv(root, "live_coverage.csv", ("shader_id", "stage", "direct_msl", "status", "recorded_draws"),
                  ((s.id, s.stage, s.checks["direct_msl"], "observed" if hits[s.id] else "unobserved", hits[s.id])
                   for s in shaders if s.stage in ("primitive", "pixel")))
    (root / "summary.json").write_text(json.dumps(report, indent=2)+"\n", encoding="utf-8")
    return report


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("inputs", nargs="+", type=Path, metavar="INPUT")
    parser.add_argument("--out", "-o", type=Path, default=Path("shader-report"), help="New output directory")
    parser.add_argument("--repo", type=Path, help="Trusted emulator checkout containing tools/extract_graphics.py")
    parser.add_argument("--probe", type=Path, default=DEFAULT_PROBE, help="Native helper built with this tool")
    parser.add_argument("--live-index", type=Path, help="Trusted prepared v2 index.json to compare with saved draw packs")
    parser.add_argument("--stage", choices=STAGES, help="Stage for explicitly supplied raw files")
    parser.add_argument("--inventory-only", action="store_true", help="Skip translation. Embedded inputs still require the helper")
    parser.add_argument("--front-record", action="append", nargs=2, metavar=("SHA256", "FILE"),
                        help="Verify an original relative front header plus allocation with --no-metal")
    parser.add_argument("--pixel-draws", action="store_true",
                        help="Also check each reduced draw in explicit PS5S inputs with --no-metal")
    parser.add_argument("--no-metal", action="store_true", help="Translate to MSL without compiling Metal functions")
    parser.add_argument("--batch-size", default=32, type=int, help="Unique shaders per helper process (1–128)")
    parser.add_argument("--timeout", type=int, default=90, help="Seconds per batch before bisection")
    parser.add_argument("--fail-on-findings", action="store_true", help="Exit 3 on shader failures in a complete run")
    parser.add_argument("--quiet", action="store_true")
    args = parser.parse_args(argv)
    if args.front_record and (not args.no_metal or args.inventory_only):
        parser.error("--front-record requires --no-metal without --inventory-only")
    if args.pixel_draws and (not args.no_metal or args.inventory_only or args.live_index or
                             not any(p.suffix.lower() == ".ps5s" for p in args.inputs)):
        parser.error("--pixel-draws requires --no-metal and a PS5S input without inventory-only or live-index")
    if not 1 <= args.batch_size <= 128 or args.timeout < 1:
        parser.error("Invalid batch size or timeout")
    if args.out.exists() or args.out.is_symlink():
        parser.error(f"Choose a new output directory. {args.out} exists")
    try:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=args.out.parent, prefix=".shader-analysis-") as temp:
            root = Path(temp).resolve()
            proofs = {}
            shaders, sources, records = discover(args, root, proofs)
            if shaders or args.front_record:
                analyze(args, shaders)
            stage = root / "report"
            stage.mkdir(mode=0o700)
            report = write_report(stage, args, shaders, sources, records, proofs)
            if args.out.exists() or args.out.is_symlink():
                raise ValueError("Output appeared during analysis")
            stage.rename(args.out)
    except (ValueError, OSError) as e:
        parser.error(str(e))
    print(json.dumps({"output": str(args.out.resolve()), **report}, indent=2))
    if report["status"] != "complete":
        return 1
    failures = report["unique_shaders_with_failures"] or report.get("geometry", {}).get("programs_with_failures")
    return 3 if args.fail_on_findings and failures else 0


if __name__ == "__main__":
    previous = os.umask(0o077)
    try:
        raise SystemExit(main())
    finally:
        os.umask(previous)
