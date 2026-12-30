#!/usr/bin/env python3
"""Offline checks for indexed, joined PS5S command streams. See tools/analyze_gpu_submission.md."""
from __future__ import annotations

import argparse
import csv
import hashlib
import json
import os
from collections import Counter, defaultdict
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import zlib

MAX_BYTES = 4 << 20
MAX_WORDS = 65536
CX, SH, UC = 0xc0039f00, 0xc0036300, 0xc0036400
DRAW = (0xc0033500, 0xc0042700)
GRID, EVENT, SCRATCH, RELEASE, ACQUIRE = 0xc0031500, 0xc0004600, 0xc0081000, 0xc0064900, 0xc0065800
WAIT, FLIP, JUMP = 0xc0021018, 0xc004105c, 0xc00c3f00
EVENTS = (0x407, 0x410, 0x2e, 0x2c)
TABLES = {CX: "CX", SH: "SH", UC: "UC"}
NAMES = {**TABLES, DRAW[0]: "draw_offset", DRAW[1]: "draw_indexed", GRID: "dispatch",
         EVENT: "event", SCRATCH: "scratch_nop", RELEASE: "release", ACQUIRE: "acquire",
         WAIT: "display_wait", FLIP: "flip", JUMP: "jump", 0xc0055000: "dma",
         0xc0027904: "tag_start", 0xc0053c00: "wait_reg_mem", 0xc0017904: "tag_end",
         0xc0002f00: "instances", 0xc0012600: "index_base", 0xc0001300: "index_size",
         0xc0017a00: "index_type", 0xc0017900: "set_uconfig", 0xc0022000: "predicate",
         0xc0023f01: "predicated_jump", 0xc0012d00: "draw_auto"}


def check(ok, message):
    if not ok:
        raise ValueError(message)


def read_file(path, limit):
    check(path.is_file(), f"Expected a regular file at {path}")
    with path.open("rb") as stream:
        data = stream.read(limit + 1)
    check(len(data) <= limit, f"{path.name} exceeds {limit} bytes")
    return data


def u64(words, i):
    return words[i] | words[i + 1] << 32


def decode(data):
    check(72 <= len(data) <= MAX_BYTES, "Bad PS5S length")
    magic, version, origin, queue, seq, pc, count = struct.unpack_from("<4s4IQI", data)
    check(magic == b"PS5S" and version == 1, "Expected PS5S v1")
    check(origin in (1, 2) and queue and seq and pc and count <= 256, "Bad submission header")
    end = len(data) - 4
    check(zlib.crc32(data[:end]) == struct.unpack_from("<I", data, end)[0], "CRC mismatch")
    pos, spans, resources = 32, [], []
    for i in range(count + 3):
        check(pos + 12 <= end, "Short descriptor")
        addr, n = struct.unpack_from("<QI", data, pos)
        pos += 12
        check(n or (i in (1, 2) and addr == 0), f"Empty buffer {i}")
        if i < 3:
            check(n <= MAX_WORDS and addr % 4 == 0, f"Invalid word buffer {i}")
        size = n * 4 if i < 3 else n
        check(pos + size <= end and addr + size <= 1 << 64, f"Bad range at buffer {i}")
        if size:
            check(all(addr >= b or addr + size <= a for a, b in spans), f"Overlap at buffer {i}")
            spans.append((addr, addr + size))
        if i == 0:
            base = addr
            words = struct.unpack_from(f"<{n}I", data, pos)
        elif i >= 3:
            resources.append((addr, addr + size))
        pos += size
    check(pos == end, "Trailing data before CRC")
    meta = dict(sequence=seq, origin=origin, queue=queue, words=len(words), resources=count,
                sha256=hashlib.sha256(data).hexdigest())
    return meta, base, words, resources


def packets(words):
    result = {}
    at = 0
    while at < len(words):
        h = words[at]
        n = 2 + ((h >> 16) & 0x3fff)
        check(h >> 30 == 3, f"Expected a type-3 packet at word {at}")
        check(at + n <= len(words), f"Packet at word {at} exceeds command length")
        result[at] = words[at:at + n]
        at += n
    return result


def boundary(base, size, stream, root_words, link):
    if link is None and root_words is None:
        return None, None
    if link is None:
        check(size + 14 <= MAX_WORDS, "Root and continuation exceed the indexed segment budget")
        cut, child = root_words - 14, None
    else:
        check(root_words is None and len(link) == 56, "Supply one 14-word link or a root length")
        p = struct.unpack("<14I", link)
        check(p[:2] == (JUMP, 1) and not any(p[4:8] + p[11:]) and 0 < p[10] < size,
              "Invalid terminal link")
        cut, child = size - p[10], u64(p, 8)
        root_end, child_end = base + (cut + 14) * 4, child + p[10] * 4
        check(size + 14 <= MAX_WORDS and base and child and child % 4 == 0 and
              max(root_end, child_end) <= 1 << 48 and (root_end <= child or child_end <= base),
              "Invalid or overlapping physical segments")
    check(cut > 0 and cut in stream, f"Split at word {cut} is not an internal packet boundary")
    return cut, child


def is_write(p):
    return bool(p) and p[0] & 0xc000ffff == 0xc0007600


def in_bank(p):
    return is_write(p) and len(p) >= 3 and any(
        lo <= p[1] and p[1] + len(p) - 2 <= hi
        for lo, hi in ((0xc, 0x2c), (0x8c, 0xac), (0x240, 0x250)))


def scratch_fields(words, at):
    """Check the complete indivisible 47-word unit. Address ownership is separate."""
    p = words[at:at + 47]
    if len(p) != 47:
        return ["length"], 0, None
    d, r, t, q = p[10:17], p[17:25], p[25:39], p[39:47]
    label, cache = u64(d, 4), 3 << 25
    stale = [i for i in range(1, 10) if p[i]]
    tests = {
        "nop": not stale or (len(stale) == 1 and p[stale[0]] == 1),
        "dma": d[0] == 0xc0055000 and d[1] & ~((1 << 31) | cache | (3 << 13)) == 0x40000000
               and not (d[2] or d[3]) and d[6] == 4 and 0 < label < 1 << 48 and label % 4 == 0,
        "release": r[0] == RELEASE and r[1] & ~cache in (0x514, 0x52d)
                   and r[2] in (0x20000000, 0x20010000) and r[3:5] == d[4:6] and r[5:] == (1, 0, 0),
        "wait": t[:4] == (0xc0027904, 0x342, 0xc8010000 | d[5], d[4]) and t[4] == 0xc0053c00
                and t[5] & ~cache == 0x13 and t[6:8] == d[4:6] and t[9] and 1 & t[9] == t[8]
                and t[10:] == (0x19, 0xc0017904, 0x342, 0xc8000000),
        "acquire": q[:7] == (ACQUIRE, 0x7fc0, 0xfffffffe, 0xff, 1, 0, 0x19)
                   and q[7] in (0x320, 0xc3a1, 0x1c3e1, 0x103c0, 0x103e0),
    }
    return [k for k, ok in tests.items() if not ok], label, stale[0] if stale else None


def copy_constants_shape(p):
    """Check the candidate Float4Buffer layout only, without reading its address."""
    if p[:2] != (0xc00e7600, 0x240):
        return None
    lo, hi, count, control = p[10:14]  # 14-slot compute write, slots 8 through 11
    base = lo | ((hi & 0xffff) << 32)
    return (0 < base <= (1 << 48) - 48 and base % 4 == 0 and hi >> 16 == 16
            and count == 3 and control == 0x4dfac)


def compare_write(stream, at, prev):
    # Only compare writes to the same exact range. Partial writes or indirect
    # tables in between may have changed the effective register state.
    current = stream[at]
    prior = stream.get(prev, ())
    changed = [i for i, (a, b) in enumerate(zip(prior[2:], current[2:])) if a != b]
    result = dict(word=at, slots=len(current) - 2, register=hex(current[1]), previous=prev,
                  identical=current == prior if prior else None,
                  changed_slots=changed if prior else None)
    shape = copy_constants_shape(current)
    if shape is not None:
        result.update(copy_constants_shape=shape, previous_copy_constants_shape=copy_constants_shape(prior))
    return result


def ordered_events(stream, at):
    return all(stream.get(at + i * 2) == (EVENT, e) for i, e in enumerate(EVENTS))


def dispatch_shape(stream, at):
    """Recognize the forms in scoped_indexed_plan.hpp and scoped_delayed_grid.hpp."""
    def packet(pos):
        return stream.get(pos, ())

    def delayed(pos):
        bank = packet(pos + 5)
        if packet(pos)[:1] != (SH,) or bank[:2] not in ((0xc00e7600, 0x240), (0xc0107600, 0x240)):
            return False
        start = pos + 5 + len(bank)
        return (ordered_events(stream, start) and packet(start + 8)[:1] == (SCRATCH,)
                and packet(start + 55)[:1] == (GRID,))

    if packet(at - 10)[:2] == (0xc0087600, 0x240) and packet(at - 15)[:1] == (SH,):
        return "direct_8"
    if packet(at - 14)[:2] == (0xc00c7600, 0x240):
        return "direct_12"
    if (packet(at - 18)[:2] == (0xc0107600, 0x240)
            and packet(at - 23)[:1] == (SH,) and delayed(at + 5)):
        return "leading_16"
    for slots in (14, 16):
        pos = at - 55 - slots - 7
        if delayed(pos) and len(packet(pos + 5)) == slots + 2:
            return f"delayed_{slots}"
    return "unmatched"


def analyze(data, root_words=None, link=None, *, require_draw=False):
    meta, base, w, resources = decode(data)
    stream = packets(w)
    if require_draw:
        check(any(p[0] in DRAW for p in stream.values()),
              "No indexed draw found. This analyzer requires an indexed GPU submission.")
    cut, child = boundary(base, len(w), stream, root_words, link)
    findings, rows = [], []
    restores, last = {}, {}
    grids, draws, scratch, barriers = [], [], [], []
    counts = Counter()
    unknown, table_coverage = Counter(), Counter()
    modes = Counter()
    source = "physical link" if child else "root length hint" if cut else "unknown"
    result = dict(capture=meta, boundary=dict(source=source, word=cut), counts=counts,
                  dispatches=grids, draws=draws, scratch=scratch, barriers=barriers,
                  dispatch_shapes=modes, table_coverage=table_coverage, unclassified_headers=unknown,
                  findings=findings, native=[])

    def note(at, code, detail, kind="structural"):
        findings.append(dict(word=at, code=code, evidence=kind, detail=detail))

    def pkt(at):
        return stream.get(at, ())

    def op(at):
        return stream[at][0] if at in stream else None

    if meta["origin"] != 2 or meta["queue"] != 1 or not base or base + len(w) * 4 >= 1 << 64:
        note(0, "indexed_input", "The live indexed planner requires origin 2, queue 1 and a usable base.")
    counts["packets"] = len(stream)
    candidates = None
    paired = None
    instances, budget = 0, 1 << 24
    scratch_parts = set()
    consumed_events = set()
    for i, (at, p) in enumerate(stream.items()):
        h = p[0]
        name = "user_write" if is_write(p) else NAMES.get(h, "unclassified")
        segment = "joined" if cut is None else "root" if at < cut else "continuation"
        row = dict(packet=i, word=at, words=len(p), header=f"0x{h:08x}", kind=name, segment=segment)
        rows.append(row)
        if name == "unclassified":
            unknown[row["header"]] += 1
        if h == JUMP:
            note(at, "unresolved_link", "A raw jump remains in this stream. External commands were not followed.", "limit")
        if h in (WAIT, FLIP):
            counts[name] += 1
        if h in TABLES:
            counts["tables"] += 1
            addr, n = u64(p, 1), p[4]
            canonical = not addr and p[3:] == (0x80000000, 0)
            if canonical and h == CX and at == 0:
                table_coverage["empty_prefix"] += 1
            elif not (addr and addr % 4 == 0 and p[3] == 0x80000000 and
                      0 < n <= 0x3fff and addr + n * 8 <= 1 << 48):
                table_coverage["invalid"] += 1
                if canonical:
                    note(at, "empty_table", f"Zero-address, zero-pair {TABLES[h]} table. Only a leading empty CX is exempt.")
                else:
                    note(at, "invalid_table", f"Bad {TABLES[h]} address, control word or pair count.")
            else:
                covered = any(lo <= addr and addr + n * 8 <= hi for lo, hi in resources)
                table_coverage["covered" if covered else "not_captured"] += 1
        if is_write(p):
            if not in_bank(p):
                note(at, "outside_user_bank", "This write cannot be a bounded queue user-register restore.")
            else:
                prev = last.get((p[1], len(p)))
                restores[at] = compare_write(stream, at, prev)
                last[p[1], len(p)] = at
        if h == 0xc0002f00:
            instances = p[1]
            if not instances:
                note(at, "instances", "NUM_INSTANCES must be nonzero.")
        if h in DRAW:
            if not instances or p[-2] * instances > budget:
                note(at, "draw_budget", "Missing instance count or more than 2^24 expanded indices.")
            budget -= p[-2] * instances
            if not draws and not grids and not counts["display_wait"]:
                q = at + len(p)
                if op(q) == SH and pkt(q + 5)[:2] == (0xc00e7600, 0x240):
                    paired = q + 21
            draws.append(at)
            if not p[-2] or p[-1]:
                note(at, "draw_fields", "Expected a nonzero index count and a zero initiator.")
            if len(draws) == 4097:
                note(at, "draw_limit", "More than 4,096 indexed draws.")
        if h == GRID:
            shape = dispatch_shape(stream, at)
            if shape == "direct_8" and p[2:4] != (1, 1):
                note(at, "buffer_grid", "A direct eight-slot store must be one-dimensional.")
            if shape == "unmatched":
                note(at, "dispatch_binding", "No recognized immediate, leading or delayed launch pattern. Check fresh SH and bank ownership.", "follow-on")
            if not all(p[1:4]) or p[4] != 0x41:
                note(at, "dispatch_fields", "Expected nonzero XYZ dimensions and flags 0x41.")
            grids.append(dict(word=at, shape=shape, xyz=p[1:4], flags=hex(p[4])))
            modes[shape] += 1
            if len(grids) == 257:
                note(at, "dispatch_limit", "More than 256 dispatches.")
        if h == EVENT and at not in consumed_events:
            if ordered_events(stream, at):
                consumed_events.update(range(at, at+8, 2))
                barriers.append(dict(events=at, after_events=at+8))
            elif p[1] == 0x407 and op(at+2) == ACQUIRE and pkt(at+2)[1] == 0:
                counts["partial_flushes"] += 1
            elif p[1] == 0x407 and op(at+2) == EVENT:
                bad = next(j for j, e in enumerate(EVENTS) if pkt(at+j*2) != (EVENT, e))
                note(at+bad*2, "event_order", "Incomplete or misordered four-event sequence.")
            elif p[1] not in EVENTS:
                note(at, "event_id", "Unrecognized graphics event.")
        if h == RELEASE and at not in scratch_parts:
            address = u64(p, 3)
            interrupt = p[2] == 0x42000000
            if (p[1] & ~0x06000000 != 0x528 or p[7] or address % 8 or
                    p[2] not in (0x60000000, 0x40000000, 0x42000000) or
                    (interrupt and (not address or at + 8 != len(w)))):
                note(at, "release_fields", "Invalid release type, alignment, control or interrupt position.")
        if h == ACQUIRE and at not in scratch_parts:
            global_acquire = p[1:3] == (0, 0xffffffff) and not p[4] and p[7] in (0x103c0, 0x103e0)
            scoped_acquire = p[1:3] == (0x4000, 0xfffffffe) and p[4] == 1 and not p[7]
            if not (p[3] == 0xff and not p[5] and p[6] == 0x19 and (global_acquire or scoped_acquire)):
                note(at, "acquire_fields", "Invalid standalone acquire range or cache policy.")
        if h == SCRATCH:
            scratch_parts.update((at+17, at+39))
            errors, label, stale = scratch_fields(w, at)
            if errors:
                note(at, "scratch_fields", "Invalid synchronization fields in " + ", ".join(errors) + ".")
            if cut and at < cut < at + 47:
                note(at, "split_scratch", "A 47-word synchronization unit crosses the segment boundary.")
            offsets = [4*stale] if stale else range(4, 40, 4)
            flat = label - (base + 4*at) in offsets
            physical = None
            if cut and at >= cut:
                # Intersect every possible NOP slot. A common candidate cannot prove ownership.
                possible = {label - 4*(at-cut) - off for off in offsets}
                possible = {a for a in possible if a > 0 and a % 4 == 0 and a+4*(len(w)-cut) <= 1 << 48
                            and (a >= base+4*(cut+14) or a+4*(len(w)-cut) <= base)}
                candidates = possible if candidates is None else candidates & possible
                if child:
                    physical = label - (child + 4*(at-cut)) in offsets
            elif cut and at+47 <= cut:
                physical = flat
            if physical is False:
                note(at, "scratch_address", "DMA target is outside the physical NOP payload or disagrees with its retained value.",
                     "linked" if child else "root hint")
            scratch.append(dict(word=at, errors=errors, flat_match=flat, physical_match=physical))

    check_barriers(result, stream, restores, paired, candidates, child, note)
    counts.update(draws=len(draws), dispatches=len(grids), barriers=len(barriers),
                  immediate_scratch=sum(b["scratch"] == b["after_events"] for b in barriers),
                  scratch=len(scratch), bad_scratch_fields=sum(bool(s["errors"]) for s in scratch),
                  flat_address_mismatches=sum(not s["flat_match"] for s in scratch))
    for key in ("tables", "partial_flushes", "display_wait", "flip"):
        counts.setdefault(key, 0)
    findings.sort(key=lambda item: item["word"])
    return result, rows


def check_barriers(result, stream, restores, paired, candidates, child, note):
    cut = result["boundary"]["word"]
    size = result["capture"]["words"]
    draws, grids = result["draws"], result["dispatches"]

    def pkt(at):
        return stream.get(at, ())

    def op(at):
        return stream[at][0] if at in stream else None

    # Check the independent route separately. Even a structurally clean
    # barrier may still leave work that cannot be passed to compiler_tail.
    terminal = False
    if cut:
        pos = cut
        while in_bank(pkt(pos)):
            pos += len(pkt(pos))
        terminal = (ordered_events(stream, cut-8) and pos > cut and pos + 63 == size and
                    op(pos) == SCRATCH and op(pos+47) == op(pos+55) == RELEASE and
                    all(p[0] != JUMP for p in stream.values()))
        b = result["boundary"]
        b.update(root_words=cut+14, continuation_words=size-cut,
                 continuation_draws=sum(a >= cut for a in draws),
                 continuation_dispatches=sum(g["word"] >= cut for g in grids),
                 continuation_scratch=sum(s["word"] >= cut for s in result["scratch"]),
                 terminal_restore_shape=terminal,
                 common_child_base_candidates=len(candidates) if candidates is not None else None)
        if not terminal and not result["counts"]["display_wait"]:
            note(cut, "independent_route",
                 "The independent two-segment route requires only bounded user writes, scratch and two final releases after the split.",
                 "linked" if child else "root hint")
        if candidates == set() and not child:
            note(cut, "segment_layout", "No single physical continuation base explains all scratch labels. Check for additional segments or invalid labels.", "follow-on")

    for barrier in result["barriers"]:
        start, pos = barrier["events"], barrier["after_events"]
        gap = []
        while op(pos) in TABLES or is_write(pkt(pos)):
            gap.append(restores.get(pos, dict(word=pos, kind=TABLES.get(op(pos), "other_write"))))
            pos += len(pkt(pos))
        found = op(pos) == SCRATCH
        accepted = found and (not gap or (terminal and start+8 == cut))
        barrier.update(gap=gap, gap_words=pos-(start+8), scratch=pos if found else None,
                       terminal_exception=bool(gap and accepted))
        if not found:
            note(start+8, "missing_scratch", "No scratch after these events and any intervening tables or writes.", "pattern")
        elif gap and not accepted:
            note(start+8, "barrier_gap", f"Events at {start} precede {pos-start-8} extra words before scratch at {pos}. The terminal restore exception does not apply.",
                 "structural" if cut or paired == start else "pattern")
        if start != paired or not found:
            continue
        expected, end = start+55, pos+47
        actual = end
        while is_write(pkt(actual)) or op(actual) in TABLES:
            actual += len(pkt(actual))
        actual = actual if op(actual) == GRID else None
        containing = next((a for a, p in stream.items() if a <= expected < a+len(p)), None)
        result["first_pair"] = dict(draw=draws[0], events=start, expected_dispatch=expected,
                                    containing_packet=containing, scratch_end_exclusive=end,
                                    reload=restores.get(end), dispatch=actual)
        if actual != expected:
            where = f"inside the packet starting at word {containing}" if containing is not None and containing != expected else "without a matching grid"
            next_text = f"Dispatch follows at {actual}." if actual is not None else "No adjacent dispatch was found."
            note(expected, "paired_offset", f"Adding 55 to the event start lands {where}. {next_text}", "follow-on")
        if actual is not None and actual > end and end in restores:
            same = restores[end]["identical"]
            state = "changed" if same is False else "repeated" if same else "new"
            note(end, "post_scratch_rebind", f"A {state} register write precedes dispatch {actual}. Preserve its order and verify which program owns it.", "follow-on")
    if paired is not None and not ordered_events(stream, paired):
        note(paired, "paired_barrier", "The first paired draw requires four ordered events here.")


def build_probe(repo, dest):
    """Compile just the planner bridge against a trusted local checkout."""
    repo, dest = repo.resolve(), dest.resolve()
    env = os.environ.copy()
    compiler = ["c++"]
    if sys.platform == "darwin":
        compiler = ["xcrun", "--sdk", "macosx", "clang++"]
        env.pop("SDKROOT", None)
    includes = ["-I" + str(repo / rel) for rel in (".", "include", "src", "experiments/live")]
    source = Path(__file__).resolve().with_name("indexed_preflight.cpp")
    subprocess.run([*compiler, "-std=c++20", *includes, source, repo / "src/gpu/commands.cpp",
                    repo / "src/gpu/submission.cpp", "-lz", "-o", dest],
                   check=True, env=env, cwd=dest.parent, timeout=120)
    return dest


def run_probe(probe, data, link=None):
    env = os.environ.copy()
    for key in ("PS5_INDEXED_FAILURE_CAPTURE", "PS5_TRACE_GPU_FAILURE"):
        env.pop(key, None)
    args = [probe.resolve()] + (["--link"] if link else [])
    res = subprocess.run(args, input=(link or b"") + data, capture_output=True, env=env, timeout=20)
    check(res.returncode == 0, f"Probe exited {res.returncode} " + res.stderr.decode(errors="replace")[:200])
    out = []
    for line in res.stdout.decode().splitlines():
        parts = line.split("\t")
        check(len(parts) >= 2, "Malformed probe output")
        mode, status, *detail = parts
        row = dict(mode=mode, status=status)
        if status == "rejected" and len(detail) == 3:
            reason, offset, header = detail
            row.update(reason=reason, word=int(offset), operation=None if header == "-" else f"0x{int(header):08x}")
        elif status == "error":
            raise ValueError(f"{mode} could not run " + " ".join(detail))
        else:
            check(status == "ok", "Bad probe status")
        out.append(row)
    check(any(r["mode"].endswith("_preliminary") for r in out), "Missing planner output")
    return out


def report(r):
    m, c, b = r["capture"], r["counts"], r["boundary"]
    out = [f"# Indexed GPU submission {m['sequence']:,}", "",
           f"{m['words']:,} words in {c['packets']:,} packets. All word offsets are zero-based within the joined stream.",
           "", "## Native checks", ""]
    if not r["native"]:
        out.append("No native probe requested. These results are static checks only.")
    for n in r["native"]:
        text = f"- {n['mode']} {n['status']}"
        if n["status"] == "rejected":
            text += f" at word {n['word']} with {n['reason']}"
            if n["operation"]:
                text += f" ({n['operation']})"
        out.append(text + ".")
    if r.get("revision"):
        out.append(f"\nThe probe checkout was at revision {r['revision']}.")
    if any(n["mode"].startswith("joined") for n in r["native"]):
        out.append("\nJoined replay uses one logical buffer. It cannot verify the original physical segment mapping.")
    out += ["", "## Packet coverage", "",
            "| Draws | Dispatches | Indirect tables | Full event groups | Immediate scratch | Partial flushes | Display waits | Flips |",
            "|---:|---:|---:|---:|---:|---:|---:|---:|",
            "| " + " | ".join(str(c[k]) for k in ("draws", "dispatches", "tables", "barriers", "immediate_scratch",
                                                   "partial_flushes", "display_wait", "flip")) + " |", ""]
    if r["dispatch_shapes"]:
        shapes = r["dispatch_shapes"]
        matched = c["dispatches"] - shapes.get("unmatched", 0)
        out.append(f"Recognized launch patterns cover {matched} of {c['dispatches']} dispatches. "
                   "The JSON lists the shape and dimensions of every dispatch.")
    if r["unclassified_headers"]:
        out.append(f"\nPackets outside the static classifier total {sum(r['unclassified_headers'].values())}.")
    out += ["", "## Static findings", ""]
    if r["findings"]:
        out += ["| Word | Evidence | Check | Observation |", "|---:|---|---|---|"]
        for f in r["findings"]:
            out.append(f"| {f['word']} | {f['evidence']} | {f['code']} | {f['detail']} |")
    else:
        out.append("No additional findings under these structural checks.")
    if any(f["evidence"] == "follow-on" for f in r["findings"]):
        out += ["", "Follow-on findings predict what could block a later stage if earlier checks are extended. "
                "The native check stops at the first rejection."]
    out += ["", "## Segments and synchronization", ""]
    if b["word"] is not None:
        out += [f"The {b['source']} places the split at word {b['word']} ({b['root_words']} root words including the 14-word jump). "
                f"The continuation spans {b['continuation_words']:,} words.", "",
                "| Continuation draws | Dispatches | Scratch units |", "|---:|---:|---:|",
                f"| {b['continuation_draws']} | {b['continuation_dispatches']} | {b['continuation_scratch']} |", ""]
    else:
        out += ["No segment boundary was supplied. Terminal restore eligibility is unresolved.", ""]
    for x in r["barriers"]:
        if not x["gap"]:
            continue
        out.append(f"- Events at {x['events']} precede {x['gap_words']} intervening words. "
                   + (f"Scratch starts at {x['scratch']}." if x["scratch"] else "Scratch was not found in the expected position."))
        for g in x["gap"]:
            if g.get("previous") is not None:
                match = "repeats" if g["identical"] else "differs from"
                out.append(f"  - The {g['slots']}-slot register write at {g['word']} {match} the write at {g['previous']}.")
            else:
                out.append(f"  - Word {g['word']} contains the {g.get('kind', 'user register')} packet.")
    pair = r.get("first_pair")
    if pair and pair["dispatch"] is not None:
        grid = next(g for g in r["dispatches"] if g["word"] == pair["dispatch"])
        dims = " × ".join(map(str, grid["xyz"]))
        out += ["", f"The first paired draw begins at {pair['draw']}. The first grid after its barrier occurs at "
                f"{grid['word']} with dimensions {dims} and flags {grid['flags']}."]
        reload = pair["reload"]
        if reload and reload.get("changed_slots"):
            slots = ", ".join(str(i) for i in reload["changed_slots"])
            out += ["", f"Compared with word {reload['previous']}, the write at {reload['word']} changes slots {slots}."]
            if "copy_constants_shape" in reload:
                before, after = (("matches" if reload[k] else "does not match") for k in
                                 ("previous_copy_constants_shape", "copy_constants_shape"))
                out += [f"The prior write {before} the copy constants descriptor layout. The new write {after} it.",
                        "This comparison does not establish the shader identity or the contents of the buffer."]
    out += ["", f"{c['scratch'] - c['bad_scratch_fields']} of {c['scratch']} scratch units passed the internal field checks. "
            f"{c['flat_address_mismatches']} labels disagree with a single flat address map."]
    if b["source"] != "physical link" and c["flat_address_mismatches"]:
        out += ["", "The original link is absent. Flat address mismatches alone do not establish bad live DMA targets."]
        if b.get("common_child_base_candidates"):
            out.append(f"The continuation labels alone allow {b['common_child_base_candidates']} possible base "
                       "addresses under a single-child layout. The analyzer does not choose one.")
    out += ["", "## Evidence limits", "",
            f"The capture contains {m['resources']} resource snapshots. {r['table_coverage'].get('not_captured', 0)} structurally valid "
            "table references lack full snapshot coverage. This does not establish a live memory failure.",
            "", "The scan cannot establish resource ownership, shader correctness, rendered output or gameplay progress.",
            "", f"Capture SHA-256 {m['sha256']}", ""]
    return "\n".join(out)


def save(out, result, rows, md):
    out.mkdir(mode=0o700, parents=True, exist_ok=False)
    (out / "report.md").write_text(md, encoding="utf-8")
    (out / "analysis.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    marks = defaultdict(list)
    for issue in result["findings"]:
        marks[issue["word"]].append(issue["code"])
    for n in result["native"]:
        if n["status"] == "rejected":
            marks[n["word"]].append(n["mode"])
    with (out / "packets.csv").open("w", newline="", encoding="utf-8") as f:
        writer = csv.DictWriter(f, fieldnames=[*rows[0], "checks"])
        writer.writeheader()
        for row in rows:
            at = row["word"]
            codes = [code if pos == at else f"{code}@{pos}"
                     for pos in range(at, at + row["words"]) for code in marks.get(pos, ())]
            writer.writerow(dict(row, checks=" ".join(codes)))


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("capture", type=Path, help="a PS5S v1 capture with the joined command words")
    split = p.add_mutually_exclusive_group()
    split.add_argument("--root-words", type=int, help="original root count including one 14-word terminal jump")
    split.add_argument("--link", type=Path, help="original terminal jump, exactly 56 bytes")
    native = p.add_mutually_exclusive_group()
    native.add_argument("--repo", type=Path, help="build the C++ planner probe using this trusted checkout")
    native.add_argument("--probe", type=Path, help="path to a previously built trusted indexed_preflight")
    p.add_argument("--out", type=Path, help="new report directory, must not exist")
    p.add_argument("--strict", action="store_true", help="return 1 on a finding, unknown header or native rejection")
    args = p.parse_args(argv)
    try:
        check(args.out is None or not args.out.exists(), "Report directory already exists")
        data = read_file(args.capture, MAX_BYTES)
        link = read_file(args.link, 56) if args.link else None
        result, rows = analyze(data, args.root_words, link, require_draw=True)
        if args.repo:
            with tempfile.TemporaryDirectory(prefix="indexed-check-") as tmp:
                probe = build_probe(args.repo, Path(tmp) / "indexed_preflight")
                result["native"] = run_probe(probe, data, link)
            if (args.repo / ".git").exists():
                rev = subprocess.run(["git", "-C", str(args.repo), "rev-parse", "HEAD"], capture_output=True, text=True, timeout=5)
                if rev.returncode == 0:
                    result["revision"] = rev.stdout.strip()
        elif args.probe:
            result["native"] = run_probe(args.probe, data, link)
        # Some error offsets point into payloads or resources. Never publish
        # that word as an operation, even when the probe reports an integer.
        headers = {row["word"]: row["header"] for row in rows}
        for native_check in result["native"]:
            if native_check.get("operation") != headers.get(native_check.get("word")):
                native_check["operation"] = None
        md = report(result)
        if args.out:
            save(args.out, result, rows, md)
        print(md)
        flagged = result["findings"] or result["unclassified_headers"] or any(n["status"] != "ok" for n in result["native"])
        return int(args.strict and bool(flagged))
    except (ValueError, OSError, subprocess.SubprocessError) as exc:
        p.error(str(exc))


if __name__ == "__main__":
    sys.exit(main())
