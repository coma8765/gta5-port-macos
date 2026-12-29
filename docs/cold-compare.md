# Read-only memory comparisons (#1165)

The opt-in compiler lowers CMP m16 or m32 with an immediate (81 /7
or 83 /7), CMP m32,r32 (39) and CMP r32,m32 (3B). The short immediate
is sign-extended to the operand width. RIP-relative addresses use the
end of the entire instruction, including the immediate. Unsupported
prefixes, other group operations and incomplete fetches still decline.

A single leaf reads exactly two or four bytes. The owner requires a
complete ordinary RAM grant before executing it. A misaligned value
is copied into aligned scratch using the same acquire ordering. Both
paths evaluate the same operand order, reconstruct the arithmetic flags
and leave all registers and source bytes untouched. An unavailable
grant hands the original instruction to checked execution before any
state change.

## Verification

Use the checked Apple silicon Release build without a generated header.
Build `cold_compare_test`, then run
`ctest --test-dir build -R '^cpu\.cold_compare$'`. The synthetic program
saves flags using PUSHFQ and POP RDX. The test compares Unicorn with
the public cold engine and the native boundary, including misalignment,
SIB, extended registers, split budgets and page faults. Additional direct
checks cover truncated immediates, RIP-relative addressing, GPU fences
and cancellation.

```sh
python3 tools/bench_peer.py --wait 900 -- env PS5_FEX_AOT_CACHE= \
  PS5_EXPERIMENT_ARM_COLD=1 PS5_FEX_CONTINUOUS=1 PS5_FEX_PRIMARY=1 \
  PS5_FEX_PREFIX_POLLS=1 PS5_FEX_MULTIBLOCK=1 PS5_FEX_LINK_REGIONS=1 \
  PS5_FEX_FAST_GUARDS=1 PS5_FEX_BUDGETREG=1 build/cold_compare_test --benchmark
```

Each of 4,096 iterations checks a signed immediate against a 16-bit
memory operand and a 32-bit register against an indexed memory operand.
Each comparison feeds a conditional branch. One warmup precedes 31
samples of calling-thread CPU time around Engine::run. Counts include
warmup.

The serial Release comparison used the same scan before and after adding
the new CMP lowering.

| Run order | Median µs | p95 µs | Checked attempts | FEX compiles |
|---|---:|---:|---:|---:|
| Prior cold owner | 935.375 | 987.584 | 262,148 | 1 |
| Native CMP | 226.333 | 239.083 | 0 | 0 |
| Native CMP | 215.292 | 245.584 | 0 | 0 |
| Prior cold owner | 919.166 | 981.375 | 262,148 | 1 |

The prior path needed four refills. Both native runs retired 786,432
non-service instructions in the owner. The timing applies to this
aligned synthetic scan. Application latency requires a separate replay.

## Empty direct branches

The linked owner can evaluate a standalone direct branch from its
metadata when the emitter produced only the return epilogue. The
published entry stays available to the unlinked control. The owner
preserves charge, cancellation, PC and edge accounting. A branch with
arithmetic or an internal polling loop always executes its emitted body.

`ARM_COLD_LINKS.branch_elided` counts skipped calls. `invocations`
continues to count actual generated calls. This reduces the denominator
of the checked-call percentage. Compare absolute calls and instruction
charges alongside that percentage.

On the same synthetic comparison scan at the later branch baseline, the
serial baseline / elided / elided / baseline medians were 221.666 /
206.667 / 227.792 / 248.416 µs. The corresponding p95 values were
240.417 / 235.208 / 243.625 / 262.625 µs. Cumulative emitted calls fell
from 655,360 to 393,216. Both versions visited 655,360 leaves, retired
786,432 instructions and made zero checked calls. Timing ranges overlap.
