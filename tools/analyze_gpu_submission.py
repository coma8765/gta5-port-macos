#!/usr/bin/env python3
"""Offline checks for indexed, joined PS5S command streams. See tools/analyze_gpu_submission.md."""
from __future__ import annotations

import argparse
from contextlib import ExitStack
from functools import lru_cache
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

if __package__:
    from . import gpu_ownership as ownership
else:
    import gpu_ownership as ownership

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


def barrier_shapes(stream):
    """Map an event group to its complete restore and synchronization boundaries."""
    shapes = {}
    for start, p in stream.items():
        if p != (EVENT, EVENTS[0]) or not ordered_events(stream, start):
            continue
        pos = start + 2*len(EVENTS)
        if stream.get(pos) == (SH, 0, 0, 0x80000000, 0):
            pos += len(stream[pos])
        while in_bank(stream.get(pos, ())):
            pos += len(stream[pos])
        scratch = pos
        for header in (SCRATCH, 0xc0055000, RELEASE, 0xc0027904, 0xc0053c00, 0xc0017904, ACQUIRE):
            if stream.get(pos, ())[:1] != (header,):
                break
            pos += len(stream[pos])
        else:
            shapes[start] = (scratch, pos)
    return shapes


def dispatch_shapes(stream, barriers):
    """Match forward from real SH bindings, including an optional bank after acquire."""
    shapes = {}
    delayed = set()

    def packet(pos):
        return stream.get(pos, ())

    for at, table in stream.items():
        if table[0] != SH or not u64(table, 1) or table[3] != 0x80000000 or not table[4]:
            continue
        bank = packet(at + len(table))
        if bank[:2] not in ((0xc00e7600, 0x240), (0xc0107600, 0x240)):
            continue
        events = at + len(table) + len(bank)
        if events not in barriers:
            continue
        _, grid = barriers[events]
        if packet(grid)[:2] == bank[:2]:
            grid += len(bank)
        if packet(grid)[:1] == (GRID,):
            shapes[grid] = f"delayed_{len(bank)-2}"
            delayed.add(at)

    for at, p in stream.items():
        if p[0] != GRID:
            continue
        if packet(at - 10)[:2] == (0xc0087600, 0x240) and packet(at - 15)[:1] == (SH,):
            shapes[at] = "direct_8"
        elif packet(at - 14)[:2] == (0xc00c7600, 0x240):
            shapes[at] = "direct_12"
        elif (packet(at - 18)[:2] == (0xc0107600, 0x240)
              and packet(at - 23)[:1] == (SH,) and at + len(p) in delayed):
            shapes[at] = "leading_16"
    return shapes


def analyze(data, root_words=None, link=None, *, require_draw=False):
    meta, base, w, resources = decode(data)
    stream = packets(w)
    if require_draw:
        check(any(p[0] in DRAW for p in stream.values()),
              "No indexed draw found. This analyzer requires an indexed GPU submission.")
    cut, child = boundary(base, len(w), stream, root_words, link)
    layouts = barrier_shapes(stream)
    launches = dispatch_shapes(stream, layouts)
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
            elif canonical and h == SH and at - 2*len(EVENTS) in layouts:
                table_coverage["empty_restore"] += 1
            elif not (addr and addr % 4 == 0 and p[3] == 0x80000000 and
                      0 < n <= 0x3fff and addr + n * 8 <= 1 << 48):
                table_coverage["invalid"] += 1
                if canonical:
                    note(at, "empty_table", f"Empty {TABLES[h]} table outside a supported restore boundary.")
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
            shape = launches.get(at, "unmatched")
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

    check_barriers(result, stream, layouts, restores, paired, candidates, child, note)
    counts.update(draws=len(draws), dispatches=len(grids), barriers=len(barriers),
                  immediate_scratch=sum(b["scratch"] == b["after_events"] for b in barriers),
                  scratch=len(scratch), bad_scratch_fields=sum(bool(s["errors"]) for s in scratch),
                  flat_address_mismatches=sum(not s["flat_match"] for s in scratch))
    for key in ("tables", "partial_flushes", "display_wait", "flip"):
        counts.setdefault(key, 0)
    findings.sort(key=lambda item: item["word"])
    return result, rows


def check_barriers(result, stream, layouts, restores, paired, candidates, child, note):
    cut = result["boundary"]["word"]
    size = result["capture"]["words"]
    draws, grids = result["draws"], result["dispatches"]

    def pkt(at):
        return stream.get(at, ())

    def op(at):
        return stream[at][0] if at in stream else None

    if cut:
        layout = layouts.get(cut - 2*len(EVENTS))
        linked = layout is not None and all(p[0] != JUMP for p in stream.values())
        terminal = (linked and layout[1] + 16 == size and
                    op(layout[1]) == op(layout[1] + 8) == RELEASE)
        b = result["boundary"]
        b.update(root_words=cut+14, continuation_words=size-cut,
                 continuation_draws=sum(a >= cut for a in draws),
                 continuation_dispatches=sum(g["word"] >= cut for g in grids),
                 continuation_scratch=sum(s["word"] >= cut for s in result["scratch"]),
                 terminal_restore_shape=terminal, independent_route_shape=linked,
                 common_child_base_candidates=len(candidates) if candidates is not None else None)
        if not linked and not result["counts"]["display_wait"]:
            note(cut, "independent_route",
                 "Expected a split after four ordered events, then an optional bounded restore and complete scratch.",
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
        barrier.update(gap=gap, gap_words=pos-barrier["after_events"], scratch=pos if found else None,
                       restore_shape=start in layouts)
        if not found:
            note(start+8, "missing_scratch", "No scratch after these events and any intervening tables or writes.", "pattern")
        elif gap and start not in layouts:
            note(start+8, "barrier_gap", "Expected at most one leading empty SH, bounded user writes and complete scratch.")
        if start != paired or start not in layouts:
            continue
        _, end = layouts[start]
        actual = end
        if pkt(end)[:2] == (0xc00e7600, 0x240):
            actual += len(pkt(end))
        actual = actual if op(actual) == GRID else None
        result["first_pair"] = dict(draw=draws[0], events=start, scratch_end_exclusive=end,
                                    reload=restores.get(end), dispatch=actual)
        if actual is None:
            note(end, "paired_grid", "Expected a grid after scratch and an optional matching bank.")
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
        out += ["No segment boundary was supplied. Physical ownership is unresolved.", ""]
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
            "", "Packet checks alone cannot establish resource ownership, shader correctness, rendered output or gameplay progress.",
            "", f"Capture SHA-256 {m['sha256']}", ""]
    return "\n".join(out)


def save(out, result, rows, md):
    out.mkdir(mode=0o700, parents=True, exist_ok=False)
    (out / "report.md").write_text(md, encoding="utf-8")
    (out / "analysis.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    if "ownership" in result:
        ownership.save_tables(out, result["ownership"])
    if not rows:
        return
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


def session_inputs(root, override):
    check(root.is_dir() and not root.is_symlink(), "Expected a session directory")
    top = sorted(root.iterdir())

    def regular(path):
        return path.is_file() and not path.is_symlink()

    def log(folder):
        return next((folder / n for n in ("ownership.log", "live.log") if regular(folder / n)), None)

    default = override or log(root)
    found = []
    for directory in [root] + [d for d in top if not d.is_symlink() and d.is_dir()]:
        captures = sorted(p for p in directory.iterdir()
                          if p.name.endswith((".ps5s", ".ps5s.preflight")) and regular(p))
        local = log(directory)
        for capture in captures:
            # Only use a generic link when there is no ambiguity about the physical submission.
            links = [capture.with_name(capture.name + ".link")]
            if len(captures) == 1:
                links.append(directory / "link.bin")
            link = next((p for p in links if regular(p)), None)
            found.append((capture, link, override or local or default))
        if not captures and local and directory != root and not override:
            found.append((None, None, local))
    if default and not any(source[2] == default for source in found):
        found.insert(0, (None, None, default))
    check(found, "No PS5S submissions or diagnostic logs in the session")
    return found


def inspect_one(capture, link_path, trace, root_words, probe, revision, all_findings):
    result = dict(findings=[], native=[])
    rows, md, flagged, link = [], "# GPU ownership trace\n", False, None
    if capture:
        data = read_file(capture, MAX_BYTES)
        link = read_file(link_path, 56) if link_path else None
        result, rows = analyze(data, root_words, link, require_draw=trace is None)
        # The indexed journal can also process a dispatch-only submission.
        check(result["draws"] or result["dispatches"], "No indexed draw or dispatch found")
        if probe:
            result["native"] = run_probe(probe, data, link)
            if revision:
                result["revision"] = revision
        # Never publish payload words as operations, even for native rejection offsets.
        headers = {row["word"]: row["header"] for row in rows}
        for native_check in result["native"]:
            if native_check.get("operation") != headers.get(native_check.get("word")):
                native_check["operation"] = None
        md = report(result)
        flagged = bool(result["findings"] or result["unclassified_headers"] or
                       any(n["status"] != "ok" for n in result["native"]))
    if trace is not None:
        digest = hashlib.sha256(link).hexdigest() if link else None
        evidence = ownership.summarize(trace, result.get("capture"), digest, all_findings)
        result["ownership"] = evidence
        md += "\n" + ownership.markdown(evidence)
        flagged |= evidence["status"] != "matched" or bool(evidence["rejections"])
    return result, rows, md, flagged


def evaluate(args):
    check(not (args.capture and args.session), "Choose a capture or --session")
    check(args.session or args.capture or args.ownership_log, "Supply a capture, --session or --ownership-log")
    check(args.capture or (args.link is None and args.root_words is None), "Split options require one capture")
    check(not args.all_findings or args.ownership_log or args.session, "--all-findings requires ownership checks")
    check(args.out is None or not args.out.exists(), "Report directory already exists")
    sources = session_inputs(args.session, args.ownership_log) if args.session else [
        (args.capture, args.link, args.ownership_log)]
    check(not (args.repo or args.probe) or any(x[0] for x in sources), "Native checks require a capture")
    flagged, entries = False, []
    read_trace = lru_cache(maxsize=2)(ownership.read_trace)
    with ExitStack() as stack:
        probe, revision = args.probe, None
        if args.repo:
            tmp = stack.enter_context(tempfile.TemporaryDirectory(prefix="indexed-check-"))
            probe = build_probe(args.repo, Path(tmp) / "indexed_preflight")
            if (args.repo / ".git").exists():
                rev = subprocess.run(["git", "-C", str(args.repo), "rev-parse", "HEAD"],
                                     capture_output=True, text=True, timeout=5)
                if rev.returncode == 0:
                    revision = rev.stdout.strip()
        dest = args.out
        if args.session and args.out:
            # Publish the directory only after every input has been validated.
            args.out.parent.mkdir(parents=True, exist_ok=True)
            tmp = stack.enter_context(tempfile.TemporaryDirectory(dir=args.out.parent))
            dest = Path(tmp) / "report"
        for i, (capture, link, log) in enumerate(sources, 1):
            trace = read_trace(log) if log else None
            if trace is None and args.session:
                trace = ([], [])
            r, rows, md, problem = inspect_one(capture, link, trace, args.root_words, probe, revision, args.all_findings)
            flagged |= problem
            if not args.session:
                if dest:
                    save(dest, r, rows, md)
                print(md)
                break
            folder = f"submission-{i:04d}"
            o = r["ownership"]
            entries.append(dict(report=folder, capture=r.get("capture"), ownership=o["status"],
                                observed=sum(h["evidence"] == "observed" for h in o["rejections"]),
                                predicted=sum(h["evidence"] == "predicted" for h in o["rejections"]),
                                unresolved=len(o["unresolved"]), flagged=problem))
            if dest:
                save(dest / folder, r, rows, md)
            else:
                print(md)
        if args.session:
            lines = ["# GPU session", "", "| Report | Queue / sequence | Ownership | Observed | Predicted | Unknown | Flagged |",
                     "|---|---|---|---:|---:|---:|---|"]
            for e in entries:
                c = e["capture"]
                name = e["report"]
                identity = f"{c['queue']} / {c['sequence']}" if c else "Trace only"
                lines.append(f"| [{name}]({name}/report.md) | {identity} | {e['ownership']} | {e['observed']} | "
                             f"{e['predicted']} | {e['unresolved']} | {e['flagged']} |")
            summary = "\n".join(lines) + "\n"
            if dest:
                (dest / "report.md").write_text(summary, encoding="utf-8")
                (dest / "analysis.json").write_text(json.dumps(dict(submissions=entries), indent=2)+"\n", encoding="utf-8")
                check(not args.out.exists(), "Report directory already exists")
                dest.rename(args.out)
            print(summary)
    return int(args.strict and flagged)


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("capture", nargs="?", type=Path, help="a PS5S v1 capture with the joined command words")
    p.add_argument("--session", type=Path, help="scan one session directory, including immediate job directories")
    p.add_argument("--ownership-log", type=Path, help="check recorded ranges, with or without a PS5S capture")
    p.add_argument("--all-findings", action="store_true", help="show every conditional prediction per job")
    split = p.add_mutually_exclusive_group()
    split.add_argument("--root-words", type=int, help="original root count including one 14-word terminal jump")
    split.add_argument("--link", type=Path, help="original terminal jump, exactly 56 bytes")
    native = p.add_mutually_exclusive_group()
    native.add_argument("--repo", type=Path, help="build the C++ planner probe using this trusted checkout")
    native.add_argument("--probe", type=Path, help="path to a previously built trusted indexed_preflight")
    p.add_argument("--out", type=Path, help="new report directory, must not exist")
    p.add_argument("--strict", action="store_true", help="return 1 for findings, unknown headers, native rejections or incomplete requested ownership checks")
    args = p.parse_args(argv)
    try:
        return evaluate(args)
    except (ValueError, OSError, subprocess.SubprocessError) as exc:
        p.error(str(exc))


if __name__ == "__main__":
    sys.exit(main())
