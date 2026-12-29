# First-touch diagnostics

Use a checked Release build with PS5_ARM_OUTER_CLOCK enabled, the signed live
worker and no generated program, static region or training input. Retain the
normal primary continuous FEX controls. In a fresh replay directory, create
separate empty directories for PS5_ARM_INPUT_ROOT and PS5_ARM_CACHE_ROOT.
Set PS5_EXPERIMENT_ARM_COLD=1, PS5_ARM_COLD_CASE=cold, PS5_FEX_TIMING=1 and
PS5_EXPERIMENT_ARM_HOST_TIMING=1. Record the options, build inventory from
arm_startup.build_inventory(build, 'cold'), and normal replay receipts.
Keep all logs and hashes private.

Run the pinned lag-one replay, including GPU drain. Compare against the
corresponding local reference after the process exits.

    python3 -B tools/arm_cold_report.py RUN REFERENCE BUILD

A nonzero exit means missing or divergent evidence. The observer uses
monotonic nanoseconds. Session entry precedes backend qualification and is
distinct from completed entry-image read. An uncached qualification can
dominate selection-to-guest latency. First guest includes checked execution.
Compilation before first guest requires real emission and publication.
The native compiler's blocking intervals are unioned across workers and split
at retirements. Checked compilation is measured at guest returns. These
windows differ under lag-one scheduling. Keep the two series separate.
A failed launch before the first flip reports only partial compilation.

ARM_COLD_GAP measures negative compilation entries. ARM_CHECKED_SITE counts
dynamic attempts and elapsed checked-engine time including retries. A site
may lack a negative entry, e.g. a slow access. In that case it is grouped as
other. ARM_CHECKED_CHARGES tracks instructions actually retired by checked
FEX. Calls, retirements and reference fallbacks differ. Counts and clocks
are diagnostic. Neither a partial sample nor a shared-host mean qualifies
the production latency gates. The report checks post-run inventories.
Archive the initial inventory separately to document the empty starting state.

## Rank reached checked forms (#1165, #1155)

Use the same C8 diagnostic settings above. No additional rollout option is
needed. In the full report, inspect `checked_forms`. For a standalone
breakdown, run the following on the local worker log.

    python3 -B tools/arm_checked_forms.py STDERR

`startup` ends at guest return 1. `gameplay` subtracts the counters at
return 1821 from those at 1940, covering 119 returns. `through_1940` is
cumulative. These are guest return windows and exclude the final GPU
drain. Each list is sorted by elapsed nanoseconds and then by calls.

* `ARM_CHECKED_TOTAL` records return, calls, retired instructions, elapsed
  nanoseconds and whether timing is enabled. The report independently
  reconciles site totals against form totals, ARM_COLD, ARM_CHECKED_CHARGES
  and FEX_FRAME. Integer clock conversion can truncate each form by less
  than one nanosecond.
* `ARM_CHECKED_FORM` records return, family, width in bits, addressing
  form, decline reason, calls, retired instructions, elapsed nanoseconds,
  retries and first attempts after invalidation. Reasons distinguish
  unsupported semantics and prefixes from memory denials, alignment
  failures, unavailable targets, vector state and capacity limits. Unsupported classifications
  remain unknown. VEX scalar widths are element widths. Packed widths
  reflect the vector length. Separate VMOVAPS and VMOVAPD names replace
  the combined vmov_aligned labels. Extra VEX families include unpacking,
  broadcasts, permutations, packed integer operations and BMI shifts.
  Unresolved encodings remain vex_unknown. Earlier aggregate logs cannot
  recover the family split. Use a fresh diagnostic to rank these forms.
* A zero-progress retry within the same checked handoff counts as another
  call. `after_invalidation` marks the first checked attempt at a previously
  classified site in a new executable generation. It does not prove that
  the instruction itself changed or that FEX recompiled it.
* Elapsed time uses the existing FEX dispatch clock, including cold
  compilation and any preemption. It excludes subsequent reference
  execution. It cannot establish thread CPU usage or total frame cost.
  With PS5_FEX_TIMING=0, `timed` is false and only counts are meaningful.

The diagnostic caches a classification on the reached block and keeps
at most 65,536 sites per engine. Excess sites are grouped as unknown.
ARM_COLD_GAP and ARM_CHECKED_SITE share session-local numeric IDs. Zero
denotes an unattributed bucket. Normalized forms preserve previous costs
when the same site changes instruction family. Raw bytes and addresses
are absent from these records.

Build the signed `cold_forms_test` target and repeat the test with CTest.

    ctest --test-dir build -R '^cpu\.cold_forms$' --repeat until-fail:2

The fixture isolates MOV and TEST immediates, byte arithmetic, an
unsupported segment prefix, scalar and packed VEX, a denied store,
a refill, an unknown instruction and a native-only control. Rewriting
MOV to TEST at one site checks separation across the gameplay boundary.
The parser also rejects missing counters and mismatched totals.

## Evaluate available gates (#1131)

Save the aggregate C8 JSON privately. Optionally supply a separate C10
warm log containing one ARM_RECIPE load and one ARM_RECIPE_SESSION row.

    python3 -B tools/arm_cold_gates.py REPORT.json --warm-log WARM_STDERR

Exit 1 reports failed or incomplete qualification. Exit 2 rejects invalid
input. A pass applies only to the named diagnostic. For the #1099 replay
the tool expects 1,940 returns, 15 capture files and 119 lag-one gameplay
frames including the final drain. It reports checked call share separately
from retired charges for first return, gameplay and the session. One frame
at or above 1% misses the strict check. Throughput counts guest returns
per wall second. CPU and adjusted host latency are per return.

The native and checked compilation windows can independently show a
threshold miss. Neither series establishes the full union of blocking
work. Missing timing never substitutes for zero time. C10 recipe hits
reuse optimizer hints and require fresh native code. They cannot meet
machine-code reuse. A matched warm replay, release validation and mapping
CPU denominators, initial input inventory, host-thread and wait checks,
and switched-session evidence still require independent verification.
