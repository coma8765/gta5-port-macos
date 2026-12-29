# Direct guest memory on the ARM owner (#1088, #1098)

## Scope and rollback

Direct memory is enabled by default on the generated ARM owner.
Leave `PS5_EXPERIMENT_ARM_DIRECT_MEMORY` unset or set it to exactly
`1`. Set it to `0` before launching a new process to restore the
control. Other explicit values also disable it. This setting selects
shared arena placement, GPU-aware grants, the bounded read-only
segment and the extra ordinary fixed reads together.

The measurements below predate the default change. To reproduce the
comparison on a current build, use explicit values for both training
and replay (`0` for A and `1` for B).

The arena keeps one allocation for CPU, checked execution, services
and Metal. It only admits complete uniformly protected host pages.
A separate read-only grant covers one private guest page with an exact
bound. An overlap with a GPU fence or watch revokes access before guest
execution resumes. The original checked path resolves exact byte and
direction conflicts. Publication takes place on the paused owner.
Leases prevent premature reuse. See the [lifetime and permission
contract](arm-arena.md) for rollback and failure cases.

## Stage decisions

Values below are experimental minus control, in milliseconds per return.
Each cell lists A/B then B/A. The early trials were run independently.
Their deltas are not additive.

| Stage | CPU mean change | Adjusted host mean change | Decision |
| --- | ---: | ---: | --- |
| [Inventory](arm-inventory.md) #1089 | — | — | Keep counters outside scoring |
| [Object proofs](arm-object-study.md) #1090 | — | — | No reusable sites among 220 definitions. Keep the offline study |
| [Stack](arm-stack-study.md) #1091 | −0.095 / +0.289 | −0.276 / +0.428 | Drop extension. Baseline already exceeds 99% |
| [Loops](arm-loops.md) #1092 | +0.705 / −1.340 | +1.329 / −2.194 | Drop because gains reversed |
| [Arena](arm-arena.md) #1093–1095 | Included below | Included below | Reservation, shared storage and revocation were prerequisites. No standalone speed claim |
| Aligned placement and immediate loads #1096 | +0.704 / +0.266 | +1.105 / +0.675 | Drop first version |
| Extra short aligned mappings | +1.111 / +0.425 | +0.758 / −0.537 | Drop |
| Bounded read-only grant before inlining | +1.336 / +1.460 | +1.447 / +1.671 | Drop this code shape |
| [Immediate loads with balanced training](arm-arena.md) #1096 | −0.177 / −0.432 | −0.113 / −0.291 | Include in opt-in comparison |
| [Ordinary fixed reads](arm-fixed-study.md) #1097 | −0.667 / −0.949 | −1.042 / −1.653 | Include in opt-in comparison |

## Reproduction

Use the [combined runtime procedure](arm-native.md) and a current FEX
prefix with the large code-buffer patch. Regenerate the private header
from the same authorized image, 16,000 ranked blocks, startup text,
warm fallback hints and a training trace ending at 1821. The integrated
plan at `dc60fb30` contained 12 graphs and 517 nodes. Keep the image
digest, shader inputs, advance route, source collector and compiler
fixed. Run the signed Release application with checked FEX, headless
audio and 1,940 returns at lag one.

For CPU profile feedback use `tools/arm_profile.py` with window
`1813:1820`, lag zero, a checked reference and distinct private output
directories for A and B. Verify all 1,820 training returns for each.
Merge the two verified parent profiles at equal weight with
`xcrun llvm-profdata merge`. Build one Release binary using that profile,
service resume, fixed pages and the outer clock. Keep digest, PC sampling,
dispatch and memory diagnostics out of the timing run.

For correctness, enable frame digests in fresh processes. For memory and
PC diagnostics use separate signed builds as in the [inventory](arm-inventory.md).
Disable graph fixed pages for those builds. Ordinary fixed-page hits and
arena hits are disjoint subsets of completed accesses. Never add the
subsets to the denominator or double count a fallback. The reported
coverage is specific to this instrumented configuration.

Hold the exclusive host benchmark lease across A1, B1, B2, A2. Each
run starts in a new process. Do not exclude slow frames. Use
`PS5_EXPERIMENT_ARM_OUTER_UPPER=1`, disable detailed FEX timing and
process returns 1822–1940 with `tools/arm_outer_clock.py --upper-only`.
Keep both final waits in the last interval. Deduct only verified blocked
GPU execution. The CPU upper bound retains unclassified execution costs.

## Combined diagnostics

**Coverage passed.** Direct hits rose from 1,917,617,391 (88.91%) to
2,156,006,802 (99.964%) of the same 2,156,787,680 ordinary payloads.
The frozen eligible and all-observed denominators coincide. The byte
count remained 13,796,261,023. This does not cover instructions inside
FEX fallback, host services or Metal. Of 228,679,645 immediate queries,
228,666,674 used the bounded segment or arena. The remaining 12,971
went through checked handling. The fixed table handled another 9,722,737
reads with 1,100,522 admissions and zero page refusals. In total 2,142
operations were denied by the checked path. Outer validations fell
from 445,023,816 to 436,401,601. A direct hit can still require a width,
domain or permission check.

The opt-in arena admitted 602 of 640 mappings at the first return.
Reservation took 7.0 µs with no immediate RSS change. There were no
eligible placement failures. The held-out window had 119 fence installs
and releases over 30,464 write range records. No mapping, protection,
rollback or read-watch changes occurred. Invalidation averaged 9.33 µs
per return, including 2.14 µs of rights marking. Instrumented validation
elapsed time averaged 37.58 ms. Diagnostic clocks include overhead and
preemption and cannot be interpreted as removable CPU time.

**The 2% helper target failed.** Both signed sample replays matched the
checked frame and output identities, logical work and all 137 digests.
Use the exact binary UUID and the [owner PC method](arm-inventory.md),
classifying the isolated arena query as a check.

| Seed | Samples | Eligible pairs | Estimated helper ms per return | Helper share of classified native time | Owner sampling gap |
| --- | ---: | ---: | ---: | ---: | ---: |
| 7193 | 75,939 | 38,445 | 5.89 | 13.77% | 14.30% |
| 8219 | 77,777 | 40,337 | 6.15 | 13.82% | 12.17% |

The stricter active-thread validation bound in #1005 is **unresolved**.
These estimates cover the sampled owner only. Including ambiguous code
raises the worst-frame estimate to 100% for both seeds. No inference
about savings follows from the percentages.

## Combined correctness and timing

**Correctness passed on the tested route.** All 23 compatibility tests
passed twice. Both signed Release digest runs, the statistics build and
both sampled runs matched the reference across 1,940 returns, all 15
outputs, 137 digests, service work, budgets, scheduling and terminal
state. Every GPU ticket completed and the last return drained the queue.
Physical dispatches and FP helper counts matched the prior compiled
control. Accounting for the same 4,223,895 compiled scalar completions
reproduces the reference logical run count at each return.

**Compilation passed.** Across the two digest and four timing processes,
initial compilation took 5.106–5.802 ms (limit <70 ms) and the largest
later stall was 0.199 ms (limit ≤16 ms).

The table shows milliseconds per return and threshold counts out of 119.
CPU is the outer upper bound. Host is adjusted for verified GPU blocking.
All four timing processes matched work and outputs. A uses the optimized
control and B enables direct memory.

| Run | CPU mean | p50 | p95 | Max | Host mean | p50 | p95 | Max | CPU ≤10 | Host ≤16 | Both |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| A1 | 14.749 | 14.706 | 15.073 | 15.545 | 23.137 | 22.985 | 23.861 | 27.584 | 0 | 0 | 0 |
| B1 | 14.363 | 14.310 | 14.733 | 15.202 | 22.811 | 22.682 | 23.674 | 26.557 | 0 | 0 | 0 |
| B2 | 14.358 | 14.313 | 14.683 | 15.086 | 22.725 | 22.626 | 23.312 | 26.445 | 0 | 0 | 0 |
| A2 | 14.965 | 14.744 | 17.006 | 17.125 | 23.567 | 23.285 | 26.370 | 27.440 | 0 | 0 | 0 |

**Both orders improved.** B1 minus A1 was −0.386 ms CPU and −0.326 ms
adjusted host. B2 minus A2 was −0.607 ms CPU and −0.842 ms adjusted
host. A2 had a slower tail. These two pairs establish direction on the
tested route and provide limited evidence about magnitude elsewhere.

**The intermediate and final timing targets failed.** Neither B mean
reached 13 ms CPU. No scored return met the joint 10 ms CPU and 16 ms
adjusted host budget. The default change uses the paired gains as
evidence. Further work needs
to identify the remaining checks and measure the unsampled worker
contribution before drawing conclusions about #1005. The rejected
stack, loop and placement alternatives have no runtime selectors.
