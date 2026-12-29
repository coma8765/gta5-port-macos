# Indexed loop proofs (#1092)

This is a rejected prototype. The sections below describe the tested code.

The [inventory](arm-inventory.md) measured 8,363,082 and 8,362,368
successful indexed accesses in two graphs. Together these accounted for
58.05% of indexed traffic. Both reload an induction variable and a base
pointer from the stack. The [stable-register study](arm-object-study.md)
could not carry a register proof across those reloads.

## Scope and recovery

The trial generated the combined header with `--arm-runtime` and compared the
optimized runtime with `PS5_EXPERIMENT_ARM_DIRECT_MEMORY` unset and set
to `1`. Only an admitted combined owner may enable this path. The emitter
recognizes single cycles where each node has exactly one retained successor.
Other edges leave the graph. The counter is a 32-bit stack word with a
constant signed step and an unsigned upper bound. All indexed operands
must occur in one node before the update. Bases come from RIP-relative
address calculations or non-overlapping pointer spills. Every other stack
access must already be in the graph stack proof. A stack pivot or another
stack store disqualifies the cycle.

Each invocation starts empty. The first body visit checks the live index
against the domain after the regular budget and cancellation guards.
A zero-trip exit never reaches admission. The planner computes the first
and last visited index for up to 65,536 iterations. For each operand,
it orders the endpoints, multiplies by the element scale, includes the
complete width of the final access, and checks the guest domain before
asking for one contiguous grant. This includes gaps between strided
elements, so an inaccessible gap can conservatively refuse admission.
A write range overlapping the live stack proof is rejected before lookup.
Overlapping data ranges retain their original load and store order.

The grant lasts for the counted iterations of this graph invocation.
The generated code still updates the guest counter and follows every
conditional edge. Early exits discard the grants. A refused chunk selects
the checked body for the remainder of this invocation. This preserves
the original fault instruction and any prior stores. External roots,
service boundaries and mapping changes cannot inherit pointers.

## Verification

For reproduction use the isolated trial at `eb81bcd4`. Configure with `PS5_ARM_NATIVE_FIXTURE=ON`, build `native_loops_test`
and `native_graph_test`, and run `ctest -R '^cpu.native_(loops|graph|graph_offsets|graph_plan)$'`.
Repeat with `PS5_ARM_MEMORY_STATS=ON` in a separate build. Each
`ARM_LOOP` record gives the frame, validations, denials, accesses and
bytes. Sum over the same inclusive window as the inventory. These counts
are a subset of `ARM_PROVEN`, which is itself within the affine row.
Validation and denial counts cover calls to the range checker. Arithmetic
and stack-alias refusals happen before those calls. A successful
speculative grant can remain unused when another operand declines.

The fixture compares registers, flags, PC, retired work and all mapped
data with the current checked graph. Each run remaps backing. Forward
and reverse byte loops each use two validations for 32 direct operands.
A strided case uses two for 16. Crossing the chunk limit takes four for
131,074. Tests also cover both graph roots, pointer changes, stack pivots,
index and pointer aliases, inter-iteration data dependencies, zero trips,
budget cuts, cancellation, overflow and an inaccessible second page.

Apple Clang 21 Release disassembly of the forward synthetic loop showed
indexed `ldrb` and `strb` with no memory helper or epoch check on the
admitted backedge. Two host-pointer null branches remained, along with
the trip countdown, guest branch, budget and cancellation checks. These
results establish the code shape only. Score the signed runner separately.

## Signed gameplay

All 16,725,450 indexed byte operations in the selected pair completed
through the range proof in the statistics build. There were 17,136
admissions without refusal, averaging 976 payload operations each.
Validations fell by 16,708,314 to 428,315,502. Direct coverage rose
from 88.91% to 89.69% on the frozen denominator. No other indexed
sites receive credit.

Release initial compilation took 11.179 ms. The peak later compile
interval was 0.192 ms.

### Comparison protocol

Use the combined ARM runtime, service resume, scratch storage and lag one
from the [inventory](arm-inventory.md). Keep the control optimized.
Train Clang on the earlier 1813–1820 window with the candidate switch
unset and verify all 1,820 training returns. Use one signed Release binary
with graph fixed pages for both modes. A leaves the switch unset. B sets
`PS5_EXPERIMENT_ARM_DIRECT_MEMORY=1`. Compare fresh A/B/B/A processes in
an exclusive host session. Include all returns 1822–1940 and both final
waits. The CPU upper bound includes unclassified execution costs.
Adjusted host deducts only verified blocked GPU execution. Times are in
milliseconds. Counts are out of 119 per run.

Separate statistics and Release digest replays matched 1,940 identities,
15 outputs, 137 available digests, guest work, service and scheduling
counts, terminal state and final drain. The [same reconciliation](arm-inventory.md)
accounts for compiled scalar calls. Neither diagnostic run enters the
timing table.

| Run | CPU mean | p50 | p95 | Max | Host mean | p50 | p95 | Max | CPU ≤10 | Host ≤16 | Both |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| A1 | 14.995 | 14.961 | 15.404 | 15.975 | 23.693 | 23.624 | 24.454 | 27.705 | 0 | 0 | 0 |
| B1 | 15.700 | 15.478 | 17.075 | 22.448 | 25.022 | 24.593 | 27.940 | 33.569 | 0 | 0 | 0 |
| B2 | 14.935 | 14.876 | 15.388 | 17.429 | 23.575 | 23.403 | 24.665 | 27.906 | 0 | 0 | 0 |
| A2 | 16.276 | 15.791 | 18.561 | 26.189 | 25.769 | 24.968 | 31.105 | 40.439 | 0 | 0 | 0 |

The A/B pair changed CPU by +0.705 ms and host by +1.329 ms (B minus A).
The B/A pair changed CPU by -1.340 ms and host by -2.194 ms (B minus A).

**Drop the candidate.** The first pair regressed both means. The reverse
pair improved both, with a slower control and a wider control tail. These
results do not establish a repeatable speedup. The planner, specialized
bodies, counters and experimental tests are absent from the final build.
