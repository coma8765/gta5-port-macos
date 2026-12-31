# Scalar loads with register consumers

In the first-touch compiler, a linked MOV, MOVZX, MOVSX or MOVSXD from RAM
can share a generated call with the following straight-line register
instructions. The normal scalar decoder emits the suffix. Another
memory operation, stack operation or vector instruction still needs a
separate entry. A register suffix may end at a forward direct Jcc or JMP.
Backward or interior edges and the instruction cap retain the original
split to preserve complete register loops. The unlinked control and
single-step paths retain their old layout.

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

## Forward direct branches

A suffix can end with one short or near Jcc or JMP with nonnegative
displacement. At least one register instruction must precede the branch.
A branch immediately after a load already has an empty call that the
linked owner can skip. The emitter stops at the branch, keeps the original
target, fallthrough and condition, and leaves successor selection to the
owner after flag reconstruction. A suffix that leaves flags untouched
uses the original incoming flags. `ARM_COLD_LINKS.load_jcc` and `load_jmp`
count completed fused exits of each kind, including untaken conditions.
Both counters are subsets of `load_tails` and their branches contribute
to `tail_instructions`.

The direct fixture checks splits at the arithmetic and branch PCs,
truncated near branches, aliased addresses, an unaligned read crossing
a fenced page, and cancellation followed by a resume with the original
load inaccessible. The Unicorn comparison covers all 16 short conditions,
near JNE and both jump encodings.

Repeat the command above with `--benchmark-forward`. Each iteration
conditionally adds an indexed word, then XORs a byte and jumps over a
failure instruction before storing the result. Alternating sign bits
force both conditional outcomes. Each batch makes 4,096 opportunities
of each kind. The backward loop branch stays separate.

| Forward scan in serial run order | Median µs | p95 µs | Generated calls | Emitted bytes |
|---|---:|---:|---:|---:|
| Prior | 319.542 | 326.500 | 851,968 | 156 |
| Fused | 226.958 | 234.458 | 589,824 | 172 |
| Fused | 225.917 | 230.542 | 589,824 | 172 |
| Prior | 316.209 | 323.209 | 851,968 | 156 |

Both versions retired 1,245,184 instructions with zero checked handoffs.
Each fused run recorded 131,072 Jcc and 131,072 JMP exits. Together they
account for the reduction of 262,144 calls. The cancellation checks added
16 bytes across the two sites.

The original straight-line control kept 524,288 calls, 917,504 charges and
148 emitted bytes. Neither new branch counter incremented. Its medians
in the same order were 193.584 / 193.958 / 200.125 / 194.584 µs, with a
small increase in the second fused run. The forward scan deliberately
makes both loads eligible. The earlier application trace did not count
these opportunities separately. Measure their frequency in a new replay.
