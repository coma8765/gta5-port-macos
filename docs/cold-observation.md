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
