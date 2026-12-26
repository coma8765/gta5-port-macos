# Native owner thread sampling

For an Apple silicon diagnostic build with the live tests enabled, configure
with `-DPS5_ARM_PC_SAMPLE=ON`. The default is OFF. Build `ps5_live` and
`arm_pc_sample_test` and run `ctest -R '^cpu\.arm_pc_sample$' --no-tests=error`
in the build directory.

Use a fresh private working directory for each local realtime launch. Set
`PS5_EXPERIMENT_ARM_NATIVE=1` and `PS5_ARM_PC_SAMPLE=1821:1940` in the launch
environment for an inclusive interval of this length. Choose a first frame of
at least 2 and at most 600 frames ending within the launch. Use zero frame lag
when comparing the boundaries with the previous guest return. The launch
reports an unscored diagnostic marker. Use a separate uninstrumented build
for performance comparisons.

Keep `arm-pc.tsv` private. It contains the local image identifier, counts,
guest return boundaries and timestamps with main-image offsets. A dash means
the instruction was outside that image. Check the matching executable and
frame sequence, both count totals, zero truncation and zero read failures
before analysis. Reject missing or incomplete files. The sampler observes
only the thread returning frames. Jittered sleep, scheduling delays and waits
affect the sample distribution. It measures neither retired work nor the
elapsed cost of removing an instruction.

## CPU-weighted memory diagnostic

For a headless native run with a generated header, add
`PS5_ARM_PC_ACTIVE_SEED=4711` to the same diagnostic environment. Use a
different nonzero unsigned 32-bit seed on each repeat. Without the seed the
sampler retains its version 1 output. The seeded mode rejects active guest
workers at checked returns, changed handoff counts and owner changes. It
does not add a clock, branch or state change to a guest memory access. The
helper, its system calls and logging can perturb scheduling. Never score
these runs or infer a speedup from their samples.

Version 2 of the private TSV adds the seed, owner thread CPU nanoseconds to
each boundary, and four fields to each sample. They are the end wall time,
the Mach user plus system CPU times before and after the PC request in
nanoseconds, and whether both snapshots reported the thread running. The
owner reads its own CPU clock immediately after the checked return timestamp.
The two clocks are not atomic. The earlier Mach reading can remain stale until
the PC query. Use successive post-query readings for interval weights.

Review the exact binary, disassembly and symbols locally. Create a private
whitespace-separated map with header `ARM_PC_CLASSES UUID`, using the 32
lowercase hexadecimal digits from that executable's Mach-O UUID. Then provide
sorted nonoverlapping half-open ranges as `START END LABEL`. Use decimal
byte offsets from the main image base aligned to four bytes, as in the TSV.
Keep the same classification rules across runs.

* `check` covers only instructions resolving guest addresses, access rights,
  bounds or fences in native execution.
* `work` covers other verified native execution, including payload transfers.
* `mixed` covers native instructions that could include both.
* `excluded` covers verified work outside this scope, including graphics,
  service bodies and unrelated telemetry. Unmapped or external PCs remain
  unknown. Leave uncertain scope unclassified.

Run `python3 -IB tools/arm_pc_active.py arm-pc.tsv classes.tsv` for per-frame
JSON without addresses. The tool rejects dropped samples and read errors.
Each eligible interval has two runnable observations within one frame, each
bracket at most 50 µs wide, at most 500 µs apart. CPU progress must be at
least 80% of elapsed time and cannot exceed it by more than 10 µs. These
diagnostic cutoffs reject likely stalls and imprecise observations. They
do not establish uninterrupted execution. The tool splits CPU time equally
between endpoints and reports all uncovered CPU time as gaps.

The denominator for `check_pct` and `with_mixed_pct` is CPU time assigned
to the three native categories. The latter counts mixed instructions as
checks. `with_unresolved_pct` additionally charges every unknown sample and
gap as native validation in both numerator and denominator. These estimates
are null without classified native time. Whole-owner CPU includes publication
and capture, so it serves only to reconcile covered and missing time.
Sampling and classification error remain. No confidence bound or full
runtime memory share follows from these estimates. A result below 2% on
this subset leaves the full criterion unverified.
