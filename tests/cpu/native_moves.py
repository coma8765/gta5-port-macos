"""Generate the independent narrow-move fixture and verify native retirement."""
import os
from pathlib import Path
import subprocess
import sys

# Seed YMM0 and YMM8, stop before and after the move, then expose both banks.
SEED = bytes.fromhex("c5fe6f07 c57e6f4720 cc")
DUMP = bytes.fromhex("cc c5fe7f4740 c57e7f4760 cc")
# L/S use XMM8, A copies XMM0 to XMM8, B reverses it, I is self-copy.
CASES = [
    ("c57a1006", "L", 4), ("c57a1106", "S", 4),  # vmovss
    ("c57b1006", "L", 8), ("c57b1106", "S", 8),  # vmovsd
    ("c5791306", "S", 8), ("c5781306", "S", 8),  # vmovlpd / vmovlps
    ("c5781006", "L", 16), ("c5781106", "S", 16),  # vmovups
    ("c5782806", "L", 16), ("c5782906", "S", 16),  # vmovaps
    ("c57828c0", "A", 16), ("c57829c0", "B", 16),
    ("c57810c0", "A", 16), ("c57811c0", "B", 16),
    ("c5f828c0", "I", 16),
    ("c4217a10444ef8", "L", 4),  # vmovss xmm8,[rsi+2*r9-8]
    ("c57a6f06", "L", 16), ("c57a7f06", "S", 16),  # vmovdqu
    ("c4217a6f444ef8", "L", 16),  # vmovdqu xmm8,[rsi+2*r9-8]
    ("c57a6fc0", "A", 16), ("c57a7fc0", "B", 16), ("c5fa6fc0", "I", 16),
    ("c57b1206", "Q", 8),   # vmovddup xmm8,[rsi]
    ("c4417855c0", "V", 16),  # vandnps xmm8,xmm0,xmm8
]
IMAGE = b"".join((SEED + bytes.fromhex(code) + DUMP).ljust(32, b"\xcc")
                 for code, _, _ in CASES)


def check(lazy, arena=False):
    trials = []
    for index, (code, kind, width) in enumerate(CASES):
        # P is read-only, U unmapped, G GPU fenced, M misaligned VMOVAPS.
        modes = "N"
        if kind in ("L", "S", "Q"):
            modes += "UG"
            modes += "M" if code in ("c5782806", "c5782906") else "D"
            if kind == "S":
                modes += "P"
        for mode in modes:
            trials.append(f"{index} {kind} {width} {mode} {len(bytes.fromhex(code))}\n")
    env = {k:v for k,v in os.environ.items() if not k.startswith("PS5_")}
    env.update(PS5_FEX_CONTINUOUS="1", PS5_FEX_PRIMARY="1", PS5_EXPERIMENT_ARM_NATIVE="1",
               PS5_FEX_PREFIX_POLLS="1", PS5_FEX_MULTIBLOCK="1", PS5_FEX_VECTOR_HINTS=str(lazy),
               PS5_FEX_LAZY_STATE=str(lazy), PS5_FEX_DIRTY_GPRS=str(lazy))
    if arena:
        env.update(PS5_EXPERIMENT_ARM_RUNTIME="1", PS5_EXPERIMENT_ARM_DIRECT_MEMORY="1")
    data = IMAGE + ''.join(trials).encode()
    p = subprocess.run([sys.argv[1]], env=env, input=data, stderr=subprocess.PIPE)
    if p.returncode:
        sys.stderr.buffer.write(p.stderr)
        p.check_returncode()
    rows = [list(map(int, line.split()[1:])) for line in p.stderr.splitlines()
            if line.startswith(b"ARM_NATIVE ")]
    if len(rows) != len(trials):
        raise RuntimeError(f"missing native records {len(rows)} / {len(trials)}")
    charged = 0
    for seq, (row, trial) in enumerate(zip(rows, trials), 1):
        charged += trial.split()[3] in ("N", "D")
        if row[0] != seq or row[2:4] != [charged, charged] or row[5] < 1 or row[6]:
            raise RuntimeError(f"native execution mismatch {trial.strip()} {row} expected {charged}")
    print(f"arena={arena} lazy={lazy} comparisons={len(trials)} native={charged} guard_exits={len(trials)-charged}")


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--fixture":
        # Let the checked engine seed and dump YMM, even when VMOVDQU is supported.
        Path(sys.argv[2]).write_bytes(b"".join(
            (b"\xcc" * len(SEED) + bytes.fromhex(code)).ljust(32, b"\xcc")
            for code, _, _ in CASES))
    else:
        check(0)
        check(1)
        check(1, arena=True)
