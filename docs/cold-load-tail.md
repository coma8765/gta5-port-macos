# Scalar loads with register consumers

In the opt-in cold owner a linked MOV, MOVZX, MOVSX or MOVSXD from RAM
can share a generated call with the following straight-line register
instructions. The normal scalar decoder emits the suffix. Another
memory operation, stack operation or vector instruction still needs a
separate entry. If decoding reaches a direct branch or the instruction
cap, the owner keeps the original split to preserve complete register
loops. The unlinked control and single-step paths retain their old layout.

The owner proves the original load before any effects. Address calculation
uses the pre-load bank and the original instruction length. An unaligned
load copies only the proven bytes into aligned scratch. The emitted load
commits before checking cancellation, just as in separate calls. A cut
there charges one instruction, preserves incoming flags and resumes at
the suffix. Stop, service and budget cuts inside the combined range select
the existing single-instruction path. No emitted loop can replay the load.

## Verification

Use the checked Apple silicon Release build without a generated header.
Build `cold_load_tail_test` and run
`ctest --test-dir build -R '^cpu\.cold_load_tail$'`. The fixture compares
the owner with its unlinked control for aliases, split points, faults,
GPU fences, carry preservation and loops. It also requests cancellation
during publication. A separate differential checks the full engine
against Unicorn with guest flags saved via PUSHFQ and POP RDX.

```sh
python3 tools/bench_peer.py --wait 900 -- env PS5_FEX_AOT_CACHE= \
  PS5_EXPERIMENT_ARM_COLD=1 PS5_FEX_CONTINUOUS=1 PS5_FEX_PRIMARY=1 \
  PS5_FEX_PREFIX_POLLS=1 PS5_FEX_MULTIBLOCK=1 PS5_FEX_LINK_REGIONS=1 \
  PS5_FEX_FAST_GUARDS=1 PS5_FEX_BUDGETREG=1 build/cold_load_tail_test --benchmark
```

Each run scans 4,096 elements using two indexed reads with ADD and XOR
consumers, a separate store and loop control. It checks the final register
and memory against a host calculation. A warmup precedes 31 measurements
of calling-thread CPU time around Engine::run. Cumulative counts include
warmup. The serial comparison used the same scan on the prior linked
owner and the fused version.

| Run order | Median µs | p95 µs | Generated calls | Emitted bytes |
|---|---:|---:|---:|---:|
| Prior | 290.625 | 307.875 | 786,432 | 132 |
| Fused | 205.000 | 232.125 | 524,288 | 148 |
| Fused | 193.333 | 220.417 | 524,288 | 148 |
| Prior | 283.250 | 299.916 | 786,432 | 132 |

All runs retired 917,504 guest instructions with zero checked handoffs.
An earlier serial repeat also reduced medians from 269.000 and 305.583 µs
to 206.042 and 233.333 µs. The extra cancellation checks increased code
size. The scan deliberately makes both loads eligible. Gameplay impact
requires its own measurement.

`ARM_COLD_LINKS.load_tails` counts completed fused calls and
`tail_instructions` counts their retired suffix instructions, excluding
the load. Each was 262,144 here. Partial cancellation increments only
the normal invocation, charge and entry counters. For unaligned reads
the prior owner handled the load in C++, so a completed fusion need
not reduce the generated invocation count.
