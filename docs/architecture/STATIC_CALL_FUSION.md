# Direct calls that return to a block ending in a jump

[Issue #1577](https://github.com/coma8765/gta5-port-macos/issues/1577)
proposed fusing a direct call, a leaf ending in a plain `RET` and the
caller's continuation ending in an unconditional direct `JMP`. At
[`7169e4db`](https://github.com/coma8765/gta5-port-macos/commit/7169e4db69a9e8420787b50afe19b02a049aeca0e1bb5ac02f033277b5eb9b5c),
the pinned Animal Well image has **zero eligible sites**. All 560 sites
within the size bounds fail the existing frame proof. A repeat of the
static analysis after the graph changes at `bd2ffca` gave the same counts.
All execution measurements below use `7169e4db`.

## Static eligibility

Use the uncapped static inventory with the normal graph and page plans.
Count each direct `CALL` once, before cloning or sharing any block bodies.
Reserve all sites already accepted by [`native_frame.trace`](../../tools/native_frame.py).
For each remaining call, follow the target and fallthrough in the same
inventory. Stop at the first failed check.

| Check | Sites excluded | Sites left |
| --- | ---: | ---: |
| Direct calls in the lowered inventory | — | 32,927 |
| Existing trace | 13 | 32,914 |
| Missing caller continuation | 1,762 | 31,152 |
| Callee does not end in a plain `RET` | 26,918 | 4,234 |
| Continuation does not end in a direct `JMP` to a native entry | 3,629 | 605 |
| Leaf exceeds 16 instructions | 34 | 571 |
| Continuation exceeds 16 instructions | 2 | 569 |
| Caller, leaf and continuation exceed 32 instructions together | 9 | 560 |
| Caller fails the frame proof | 548 | 12 |
| Leaf fails the frame proof | 12 | 0 |

Apply `Frame.block` to the caller and leaf in order on the same frame,
including the call's stack write and the leaf's return-slot read. Of the
12 leaf failures, six occur at `lea`, five at `mov` and one at `vmulss`.
Trying the outer-caller `Frame.prefix` rules also leaves zero sites.
None reach the continuation proof, the minimum of two forwarded loads or
any duplication limit. Changing the ranking cannot recover a site.

## Execution counts

A signed Release `-O3` static worker ran the [181-submission check](../../.github/static_benchmark.py)
with detailed timing off and on. Both launches reused the verified cache,
admitted the worker and left the input unchanged. The first submission
retired 19,427,625 checked instructions in each run. Intervals 2–181 had
zero checked calls, checked retirements or runtime compilation.

A separate diagnostic counted committed native direct calls over the same
**unrendered** intervals 2–181. It kept the static graph and page plans
fixed. For each matching shape, it recorded the budget at entry, checked
the actual target at the leaf's return and counted the final jump only
after a matching return. The dispatch counters reconciled for all 181
submissions. No checked or reference calls occurred in the measured
intervals.

| Call route | All direct calls | Bounded RET → JMP shape |
| --- | ---: | ---: |
| Ordinary tail | 21,842,047 | 202,553 |
| Shared resume | 1,682,553 | 20,603 |
| Graph-local edge | 3,420 | 1,440 |
| Tail out of a graph | 180 | 0 |
| Inside an existing frame trace | 3,462,739 | 0 |
| **Total** | **26,990,939** | **224,596** |

Existing frame traces ran 3,455,359 times. A trace can include an outer
call. Another 471 calls reached existing trace sites with insufficient
budget. Among the remaining calls, 20,090,441 lacked a plain leaf return
and 3,212,692 lacked a direct jump continuation.

All 224,596 shape matches failed the caller proof. Entry budgets ranged
from 9,538 to 99,978 instructions. Each observed leaf returned to the
exact fallthrough and each continuation committed its jump. Both edges
were already local in 1,440 cases. The rest accounted for 446,312
cross-function tails. The whole interval recorded 107,968,901 tails,
7,026,920 dynamic lookup hits and 1,662,895 misses.

The baseline worker's ARM64 `__TEXT,__text` section was 23,012,088 bytes.
The private counters added 570,528 bytes (2.48%). Both measurements used
the same dispatch diagnostics. The extra instrumentation was removed
after the experiment.

## Decision

The lag-one Metal diagnostic admitted the worker but stopped at
`dispatch_limit` after 129,914 dispatches, before submission 1. The
[independent baseline in #1578](https://github.com/coma8765/gta5-port-macos/pull/1578)
reported the same stop, 1,203,872,843 native charges, two checked
retirements and 21,612 services. No paired comparison completed here.
The 1,940 frame identities, 15 captures and counts for returns 1822–1940
remain unverified. The skip-draw counts cannot establish gameplay coverage.

With zero eligible sites there were no attempts, completions or runtime
declines for the proposed fusion. The required 50% reduction per eligible
invocation has an empty denominator. The emitter stays unchanged, with
zero additional bytes of production code and zero transfers saved. No
candidate proceeded to paired timing, cold builds or The Pathless replay.
