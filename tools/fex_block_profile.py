"""Rank FEX IR blocks by sampled on-CPU time, with compile-time ARM64 listings."""
import argparse
from bisect import bisect_left
from collections import Counter, defaultdict
import json
from statistics import median
from fex_attribution import category, rows


def group(op):
    if op in {"CheckedTLB", "RAMMiss", "CheckedAcquire", "CheckedRelease"}:
        return "checked-memory"
    if op.startswith(("CheckedCut", "CheckedCancel", "CheckedReserve", "CheckedRefund",
                      "CheckedStart", "CheckedInterior")):
        return "guard-budget"
    if op == "UnalignedOrProbe":
        return "unaligned-or-probe"
    if op.startswith(("Spill", "Fill")):
        return "spill-fill"
    return category(op)


def line(stream):
    s = stream.readline()
    if not s.endswith("\n"):
        raise ValueError("missing or truncated block map record")
    return s[:-1].split("\t")


def regions(stream):
    # The same guest entry and host base can recur after code cache reuse.
    # Number publications in file order so both passes select the same bytes.
    publication = 0
    while True:
        header = stream.readline()
        if not header:
            return
        tag, base, entry, count = header.rstrip("\n").split("\t")
        base, entry, count = int(base, 16), int(entry, 16), int(count)
        if (tag != "region" or not header.endswith("\n") or count < 0
                or base % 4 or not 0 < base < 2**64 or not 0 <= entry < 2**64):
            raise ValueError("bad region header")
        publication += 1
        end = base
        for _ in range(count):
            offset, block, op, data = line(stream)
            start, block = base + int(offset, 16), int(block)
            code = bytes.fromhex(data)
            if (not code or not op or block < 0 or start < end or start % 4
                    or len(code) % 4 or start + len(code) > 2**64):
                raise ValueError("invalid or overlapping emission")
            end = start + len(code)
            yield (entry, base, block, publication), start, op, code


def sample_weights(path, pid, tid, begin, end):
    ns, counts = Counter(), Counter()
    for row, resolve in rows(path, "time-profile", pid):
        t = int(resolve(row.find("sample-time")).text)
        if not begin <= t < end:
            continue
        thread = resolve(row.find("thread"))
        if thread is None or int(resolve(thread.find("tid")).text) != tid:
            continue
        state = resolve(row.find("thread-state"))
        if state is None or state.text != "Running":
            continue
        weight = int(resolve(row.find("weight")).text)
        if weight <= 0:
            raise ValueError("invalid sample weight")
        stack = resolve(row.find("tagged-backtrace"))
        trace = resolve(stack.find("backtrace")) if stack is not None else None
        leaf = resolve(trace.find("frame")) if trace is not None else None
        pc = int(leaf.get("addr"), 16) if leaf is not None and leaf.get("addr") else None
        ns[pc] += weight
        counts[pc] += 1
    if not counts:
        raise ValueError("no samples for selected process, thread and interval")
    return ns, counts


def gameplay(path, first, last):
    times, completed = {}, set()
    with open(path) as log:
        for record in log:
            if "PS5_FEX_BLOCK_MAP" in record and ("incomplete output" in record or
                                                    record.startswith("PS5_FEX_BLOCK_MAP:")):
                raise ValueError("block map write failure")
            if record.startswith("FEX_FRAME "):
                values = record.split()[1:]
                seq = int(values[0])
                if first - 1 <= seq <= last:
                    if seq in times:
                        raise ValueError("duplicate FEX frame")
                    times[seq] = int(values[17])
            if record.startswith("RT_FRAME "):
                r = json.loads(record[9:])
                seq = r["sequence"]
                if first <= seq <= last:
                    if (r["origin"] != "live" or r["status"] != "gpu_completed"
                            or r["frame_lag"] != 0 or r["output_reused"] or r["cross_frame"]
                            or seq in completed):
                        raise ValueError(f"invalid or duplicate live frame {seq}")
                    completed.add(seq)
    if len(completed) != last - first + 1 or len(times) != len(completed) + 1:
        raise ValueError("incomplete gameplay window")
    ms = [(times[i] - times[i-1]) / 1e6 for i in range(first, last + 1)]
    if min(ms) <= 0:
        raise ValueError("missing, reset or disabled FEX timing")
    return dict(first=first, last=last, frames=len(ms), fex_elapsed_median_ms=median(ms),
                fex_elapsed_mean_ms=sum(ms)/len(ms))


def rank(stream, ns, counts, frames, top):
    pcs = sorted(pc for pc in ns if pc is not None)
    owner = {}
    for key, start, op, code in regions(stream):
        for i in range(bisect_left(pcs, start), bisect_left(pcs, start + len(code))):
            pc = pcs[i]
            owner[pc] = None if pc in owner else (key, op)
    blocks, categories, operations = Counter(), Counter(), Counter()
    hits, unknown = Counter(), Counter()
    for pc, weight in ns.items():
        if pc not in owner:
            unknown["unmapped"] += weight
        elif owner[pc] is None:
            unknown["ambiguous"] += weight
        else:
            key, op = owner[pc]
            blocks[key] += weight
            hits[key] += counts[pc]
            categories[group(op)] += weight
            operations[op] += weight
    if not blocks:
        raise ValueError("no uniquely mapped samples")
    scale = frames * 1e6
    def costs(counter):
        return {k: v / scale for k, v in counter.most_common()}
    hot = blocks.most_common(top)
    selected = {k for k, _ in hot}
    listing = defaultdict(list)
    # Keep only the hottest blocks in memory. Recycled addresses never get credit.
    stream.seek(0)
    line(stream)
    for key, start, op, code in regions(stream):
        if key in selected:
            listing[key].append((start, op, code))
    result = []
    for key, weight in hot:
        entry, base, block, publication = key
        asm = []
        for start, op, code in listing[key]:
            for addr, text in disassemble(start, code):
                # Match the same half-open interval as the emission lookup.
                # Instruments may place a leaf inside the four-byte instruction.
                cost = sum(ns[pc] for pc in range(addr, addr + 4)
                           if owner.get(pc) == (key, op))
                asm.append(dict(pc=hex(addr), ir=op, asm=text, sampled_ms_frame=cost/scale))
        result.append(dict(guest_region=hex(entry), host_base=hex(base), ir_block=block,
                           publication=publication,
                           samples=hits[key], sampled_ms_frame=weight/scale, arm64=asm))
    # A sensitivity calculation, never an assertion that this work can be removed.
    scenarios = {k: v * 0.25 / scale for k, v in categories.most_common()}
    return dict(samples=sum(counts.values()), thread_sampled_ms_frame=sum(ns.values())/scale,
                scenario_ms_frame_if_category_cost_falls_25pct=scenarios,
                mapped_ms_frame=sum(blocks.values())/scale, excluded_ms_frame=costs(unknown),
                category_ms_frame=costs(categories), ir_ms_frame=costs(operations), hot=result)


def disassemble(start, code):
    from capstone import Cs, CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN
    if not hasattr(disassemble, "decoder"):
        disassemble.decoder = Cs(CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN)
    for offset in range(0, len(code), 4):
        word = code[offset:offset+4]
        pc = start + offset
        decoded = next(disassemble.decoder.disasm_lite(word, pc), None)
        yield pc, (f"{decoded[2]} {decoded[3]}".rstrip() if decoded else ".byte " + word.hex())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("map")
    parser.add_argument("profile", help="same-run time-profile XML")
    parser.add_argument("log", help="same-run emulator stderr")
    parser.add_argument("--tid", type=lambda x: int(x, 0), required=True)
    parser.add_argument("--begin-ns", type=int, required=True, help="trace time at previous frame end")
    parser.add_argument("--end-ns", type=int, required=True, help="trace time at final frame end")
    parser.add_argument("--first", type=int, default=1821)
    parser.add_argument("--last", type=int, default=1940)
    parser.add_argument("--top", type=int, default=20)
    args = parser.parse_args()
    if not (0 <= args.begin_ns < args.end_ns and 1 < args.first <= args.last and args.top > 0):
        parser.error("invalid interval or block count")
    window = gameplay(args.log, args.first, args.last)
    with open(args.map, encoding="ascii") as stream:
        version, pid = line(stream)
        if version != "fex-block-v2" or int(pid) <= 0:
            parser.error("invalid block map header")
        ns, counts = sample_weights(args.profile, int(pid), args.tid, args.begin_ns, args.end_ns)
        report = rank(stream, ns, counts, window["frames"], args.top)
    print(json.dumps(dict(pid=int(pid), tid=args.tid, begin_ns=args.begin_ns,
                          end_ns=args.end_ns, **window, **report), indent=2))


if __name__ == "__main__":
    main()
