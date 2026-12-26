"""Check one complete probe CSV and summarize paired thread CPU differences."""
import csv
import statistics
import sys

COUNTS = {
    "hot": (4, 0, 0), "mixed": (2, 2, 0), "collision": (4, 0, 0),
    "cross": (2, 2, 0), "rights": (2, 0, 2), "fenced": (1, 1, 2),
    "denied": (0, 0, 4),
}
MODES = ["control", "lookup", "full", "payload"]
REPEATS = 262144


def compare(rows):
    batches = {}
    for row in rows:
        name, index, mode, reads, writes, denied, elapsed = row
        key = name, int(index)
        counts = tuple(map(int, (reads, writes, denied)))
        if (name not in COUNTS or key[1] not in range(16) or mode not in MODES
                or counts != tuple(n * REPEATS for n in COUNTS[name])
                or int(elapsed) <= 0 or mode in batches.get(key, {})):
            raise ValueError("invalid probe data")
        batches.setdefault(key, {})[mode] = int(elapsed)
    for name in COUNTS:
        for index in range(16):
            batch = batches.get((name, index), {})
            shift = index // 2 % 4
            order = MODES[shift:] + MODES[:shift]
            if list(batch) != (order[::-1] if index % 2 else order):
                raise ValueError("missing or misordered probes")
            c, l, f, p = (batch[m] for m in MODES)
            yield name, (l - c, p - c, f - p, f - p - l + c)


if __name__ == "__main__":
    with open(sys.argv[1], newline="") as source:
        reader = csv.reader(source)
        if next(reader) != "trace,round,mode,allowed_reads,allowed_writes,denied,thread_ns".split(","):
            raise ValueError("unexpected CSV header")
        pairs = list(compare(reader))
    print("trace,contrast,min_ns_per_op,median_ns_per_op,max_ns_per_op")
    for trace in COUNTS:
        for i, label in enumerate(("lookup-control", "payload-control", "full-payload", "interaction")):
            values = [v[i] / (4 * REPEATS) for name, v in pairs if name == trace]
            print(trace, label, min(values), statistics.median(values), max(values), sep=",")
