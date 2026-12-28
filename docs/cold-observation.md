# First-touch diagnostics

Use a checked Release build with PS5_ARM_OUTER_CLOCK enabled, the signed live
worker and no generated program, static region or training input. Retain the
normal primary continuous FEX controls. In a fresh replay directory, create
separate empty directories for PS5_ARM_INPUT_ROOT and PS5_ARM_CACHE_ROOT.
Set PS5_EXPERIMENT_ARM_COLD=1, PS5_ARM_COLD_CASE=cold, PS5_FEX_TIMING=1 and
PS5_EXPERIMENT_ARM_HOST_TIMING=1. Record the options, build inventory from
arm_startup.build_inventory(build, 'cold'), and normal replay receipts.
Keep all logs, hashes and site addresses private.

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
