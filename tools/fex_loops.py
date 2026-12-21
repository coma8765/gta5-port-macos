"""Rank direct backward transfers in one private checked FEX window."""
import argparse
import csv
from pathlib import Path
import re
import sys


def number(token, base=10):
    pattern = r"[0-9a-fA-F]{1,16}" if base == 16 else r"[0-9]{1,20}"
    if not re.fullmatch(pattern, token) or int(token, base) >= 1 << 64:
        raise ValueError("invalid counter or address")
    return int(token, base)


def rank(lines, after, through):
    whole = after is None and through is None
    if not whole and (after is None or through is None or after < 0 or through <= after):
        raise ValueError("empty window")
    seen = set()
    complete = False
    rows = []
    for line in lines:
        if line.startswith("FEX_ARMS "):
            _, pc, target, fall, hits, skips = line.split()
            pc, target, fall = (number(x, 16) for x in (pc, target, fall))
            hits, skips = number(hits), number(skips)
            if (complete or pc in seen or len(seen) >= 65536 or not (hits or skips)
                    or (target == fall and target <= pc and skips)
                    or (target != fall and not 1 <= fall - pc <= 15)):
                raise ValueError("inconsistent branch records")
            seen.add(pc)
            if target <= pc and hits:
                rows.append((pc, target, "jmp" if target == fall else "jcc", hits, skips))
        elif line.startswith("FEX_LOOP_TOTAL "):
            _, count, status = line.split()
            if not whole or complete or status != "complete" or number(count) != len(seen):
                raise ValueError("wrong, incomplete or duplicate total")
            complete = True
        elif line.startswith("FEX_WINDOW "):
            _, start, end, count, status = line.split()
            if (complete or status != "complete" or
                    (number(start), number(end), number(count)) != (after, through, len(seen))):
                raise ValueError("wrong, incomplete or duplicate window")
            complete = True
    if not complete:
        raise ValueError("missing counter trailer")
    return sorted(rows, key=lambda row: (-row[3], row[0]))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--after", type=int)
    parser.add_argument("--through", type=int)
    parser.add_argument("--total", action="store_true")
    args = parser.parse_args()
    if args.total != (args.after is None and args.through is None):
        parser.error("specify --total or both frame boundaries")
    with args.log.open(errors="replace") as stream:
        rows = rank(stream, args.after, args.through)
    writer = csv.writer(sys.stdout)
    writer.writerow(("branch_hex", "target_hex", "kind", "taken", "fallthrough",
                     "taken_per_frame", "backward_distance_bytes"))
    for pc, target, kind, hits, skips in rows:
        writer.writerow((f"{pc:x}", f"{target:x}", kind, hits, skips,
                         "" if args.total else f"{hits / (args.through - args.after):.3f}", pc - target))


if __name__ == "__main__":
    main()
