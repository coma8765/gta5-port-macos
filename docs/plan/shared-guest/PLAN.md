# Qualifying a third application on the unified runtime

The private workload is GTA VI. Production behavior must be derived from the guest ABI, metadata, capabilities and submitted work. Never select a handler by title, digest, address, archive name or frame number. Keep private images, logs and input scripts outside Git.

One issue owns one merge including its tests. Start M1 and P1 independently. Use the common route delivered by #886–888 for private qualification. Reuse #887 for navigation and confirmation. A visible menu is a prerequisite for Q1 and T3. No new launch mode or separate menu harness is planned.

The historical run rejected a fixed 64 KiB GPU-only mapping for physical overlap below the byte budget. The guest tested the return value and executed INT 0x41 on failure. The rejection alone does not establish whether the old view was stale or the ABI permits an alias. A single black saved sample does not establish that all frames were black.

## Merge order

| Issue | Single deliverable | Requires |
|---|---|---|
| [M1 · #916](https://github.com/coma8765/gta5-port-macos/issues/916) | Compile map tracing out of ordinary builds and identify rejected overlap owners | None |
| [P1 · #917](https://github.com/coma8765/gta5-port-macos/issues/917) | Reject incomplete service CPU intervals | None |
| [M3 · #918](https://github.com/coma8765/gta5-port-macos/issues/918) | Reconstruct the lifetime of the conflicting physical page | #916 and #888 |
| [P2 · #919](https://github.com/coma8765/gta5-port-macos/issues/919) | Measure whether handler timing covers all service work | #917 |
| [Q1 · #920](https://github.com/coma8765/gta5-port-macos/issues/920) | Add a third private application to the restart matrix | #918 and #888, with a reachable menu |
| [T3 · #921](https://github.com/coma8765/gta5-port-macos/issues/921) | Verify controllable movement after loading | #920 |
| [T4 · #922](https://github.com/coma8765/gta5-port-macos/issues/922) | Verify control survives a streaming transition | #921 |
| [P3 · #923](https://github.com/coma8765/gta5-port-macos/issues/923) | Rank service costs in violating gameplay frames | #919 and #922 |

## M1 · Compile map tracing out of ordinary builds and identify rejected overlap owners

**Prerequisites** — None

**Motivation** — Run 104 names physical_overlap but omits the existing view. Without the other interval we cannot distinguish exact reuse from a partial collision. The existing rejection path still reads an environment variable in Release. Eliminate that diagnostic cost while retaining required overlap validation.

**Diagnostics if needed** — No new runtime tracking. If a conflict occurs, scan for matching views only on the enabled rejection path.

**Code area** — Build configuration and src/services/scoped_map.hpp · ScopedMap::map

**Merge** — Define PS5_TRACE_SCOPED_MAP as a CMake option default OFF. Force the effective compile definition OFF in Release even with a cached ON or environment value 1. Use one consistent definition in every translation unit that includes the header. Compile out traced_failures, getenv, formatting, strings and diagnostic scans when disabled. In an opted-in non-Release build, require the environment value 1 as well. Inspect matching intervals only after the existing physical_overlap rejection. Report conflicting bases, size and intersection. Preserve the existing successful map path.

**Acceptance test** — Test default, explicit Release ON, diagnostic ON with runtime unset, 0 and 1. Only the last emits details. Map adjacent 64 KiB views and request a 64 KiB view starting 32 KiB into the first. Expect two 32 KiB intersections and unchanged state. Compare optimized map code and object sizes against a trace-free control. Require no added instructions, branches, allocations, counters, trace strings or option lookup in default and Release builds.

**Excluded** — No changes to mapping policy, release behavior, or normal overlap checks.

**Closure** — Merge only this change with the stated test. Attach the test result. Split unrelated defects into separate issues.

Use generated fixtures in Git. Keep private input and expected images local. No production routing by title, digest, address or call order.

One issue, one PR with its regression tests. Keep Animal Well and The Pathless compatible. Start from current origin/master in an isolated worktree.

## P1 · Reject incomplete service CPU intervals

**Prerequisites** — None

**Motivation** — Startup and incomplete intervals can distort the 5 ms comparison. Define which measurements qualify before interpreting timing data.

**Diagnostics if needed** — Use synthetic traces and existing SERVICE_NS samples. No production timing changes.

**Code area** — Offline service trace reducer

**Merge** — Classify startup, complete flip-to-flip intervals and unfinished tails separately. Reject missing interval boundaries. Label sums from SERVICE_NS as estimates until cross-boundary and deferred accounting is verified.

**Acceptance test** — Use synthetic intervals of 4,999,999 and 5,000,000 ns. Exactly the second violates the strict limit. Exclude startup and trailing samples. Missing boundaries invalidate the report.

**Excluded** — No profiler or execution changes.

**Closure** — Merge only this change with the stated test. Attach the test result. Split unrelated defects into separate issues.

Use generated fixtures in Git. Keep private input and expected images local. No production routing by title, digest, address or call order.

One issue, one PR with its regression tests. Keep Animal Well and The Pathless compatible. Start from current origin/master in an isolated worktree.

## M3 · Reconstruct the lifetime of the conflicting physical page

**Prerequisites** — #916 and #888

**Motivation** — The guest checks the failed map result and then traps. Whether the first owner should survive determines which fix is correct. Suppressing the interrupt would hide the missing behavior.

**Diagnostics if needed** — If owner ranges are insufficient, use a trace-only session table for allocation IDs and split history. Compile the table and its tests only in an explicitly enabled non-Release build. Require runtime PS5_TRACE_SCOPED_MAP=1 for collection. No changes to mapping records, checkpoints or ordinary builds.

**Code area** — tests/services/scoped_map.cpp and a sanitized event fixture

**Question** — Was an old view retained after release, were two live views requested, or was the request invalid? A trace alone cannot establish permission to alias.

**Merge** — Add a minimized replay of the first conflict with relocated addresses. Record the existing and requested view ranges, request flags, allocation lifetime and prior release result. Document which behavior an authorized reference supports. If no reference establishes alias semantics, record that uncertainty and keep the question open.

**Acceptance test** — Replay at two different bases and identify the same ownership transition. Include a nonoverlapping control. If the conflict disappears, attach two clean reproductions that progress beyond equivalent work.

**Excluded** — No alias implementation, forced success, budget increase or interrupt suppression.

**Required before closing this research issue**
- [ ] Merge the diagnostic or reproducer with its own test and attach sanitized findings from the applicable build (post-#888 for private runs).
- [ ] Create a linked GitHub implementation issue for each confirmed gap. One child = one behavior change + its regression test + one merge. Record expected behavior, failing fixture, target function, dependencies and private rerun criterion. Link an existing equivalent issue instead of duplicating it.
- [ ] Post child URLs on the parent and link each child back. Keep an inconclusive investigation open. If no gap exists, attach passing evidence and record why no fix is needed.
- [ ] Keep fixes out of this PR. Each child closes only after its regression and private rerun pass.

Use generated fixtures in Git. Keep private input and expected images local. No production routing by title, digest, address or call order.

One issue, one PR with its regression tests. Keep Animal Well and The Pathless compatible. Start from current origin/master in an isolated worktree.

## P2 · Measure whether handler timing covers all service work

**Prerequisites** — #917

**Motivation** — ServiceTimer samples the calling thread. Deferred work can escape that span and nested spans can count the same CPU time twice. Validate attribution before certifying the target.

**Diagnostics if needed** — Use a test-only per-thread timing ledger for calibration. No new production counters.

**Code area** — ServiceTimer in experiments/live/scoped_live.cpp and a generated timing fixture

**Question** — Which CPU spans are omitted, duplicated or assigned to the wrong frame? File one accounting fix per independent defect.

**Merge** — Add a calibration test for nested handlers, retries, work crossing a flip and deferred worker work. Compare interval totals with an independent per-thread CPU ledger.

**Acceptance test** — Use deterministic synthetic timestamps. Require exact totals with no double counting. Document each unsupported attribution case. Block performance certification until coverage is proven.

**Excluded** — No optimization or claim based on per-call means.

**Required before closing this research issue**
- [ ] Merge the diagnostic or reproducer with its own test and attach sanitized findings from the applicable build (post-#888 for private runs).
- [ ] Create a linked GitHub implementation issue for each confirmed gap. One child = one behavior change + its regression test + one merge. Record expected behavior, failing fixture, target function, dependencies and private rerun criterion. Link an existing equivalent issue instead of duplicating it.
- [ ] Post child URLs on the parent and link each child back. Keep an inconclusive investigation open. If no gap exists, attach passing evidence and record why no fix is needed.
- [ ] Keep fixes out of this PR. Each child closes only after its regression and private rerun pass.

Use generated fixtures in Git. Keep private input and expected images local. No production routing by title, digest, address or call order.

One issue, one PR with its regression tests. Keep Animal Well and The Pathless compatible. Start from current origin/master in an isolated worktree.

## Q1 · Add a third private application to the restart matrix

**Prerequisites** — #918 and #888, with a reachable menu

**Motivation** — A third private workload may leave mappings, input or tickets alive that two-title testing never exercises. Returning to a previous application exposes cross-session contamination.

**Diagnostics if needed** — If output is missing, compare retired, unchanged, saved and failed captures. Match the slot generation to the presentation callback only for stale or missing output. Reuse existing pixel, window lifecycle and queue tests. If routing is unclear, verify a generated archive read through the default launcher.

**Code area** — tools/compatibility_pair.py or the #887 successor

**Merge** — Parameterize the existing restart test with one additional private input. Run Animal Well → GTA VI → The Pathless → GTA VI → Animal Well on one build, cold and warm. Retain the independent generated guest.

**Acceptance test** — Require five distinct session identities per sequence, the same common route, the menu check for each private guest and no carried input or pending display ticket. Reject a deliberately reused session identity.

**Excluded** — No performance gate or production title list.

**Closure** — Merge only this change with the stated test. Attach the test result. Split unrelated defects into separate issues.

Use generated fixtures in Git. Keep private input and expected images local. No production routing by title, digest, address or call order.

One issue, one PR with its regression tests. Keep Animal Well and The Pathless compatible. Start from current origin/master in an isolated worktree.

## T3 · Verify controllable movement after loading

**Prerequisites** — #920

**Motivation** — A menu or loading animation can continue even when simulation input is stalled. A controlled position change tests progress in the game world.

**Diagnostics if needed** — When input has no effect, compare pad delivery with the presented frame and a no-input control. Keep references private.

**Code area** — Private integration harness used in #920

**Merge** — Add one movement action against a fixed disposable starting state. Compare against a no-input run from the same state.

**Acceptance test** — Record a reviewed position or landmark change attributable to input and continued frame progress after release. Loading animation alone fails.

**Excluded** — No streaming optimization or gameplay-specific production logic.

**Closure** — Merge only this change with the stated test. Attach the test result. Split unrelated defects into separate issues.

Use generated fixtures in Git. Keep private input and expected images local. No production routing by title, digest, address or call order.

One issue, one PR with its regression tests. Keep Animal Well and The Pathless compatible. Start from current origin/master in an isolated worktree.

## T4 · Verify control survives a streaming transition

**Prerequisites** — #921

**Motivation** — An initial movement response does not exercise a transition that waits for new assets. A second response after a verified completion catches a blocked consumer.

**Diagnostics if needed** — For a stalled read, correlate request ID, destination generation, publication, notification and first guest use. Check session-local first-read suppression on restart. Test offsets above 4 GiB with distinct high and low sentinels only if truncation is suspected.

**Code area** — Private integration harness used in #920

**Merge** — Capture one traversal with a completed archive request during movement and a second input response after completion.

**Acceptance test** — Require ordered evidence of movement, verified read, completion and a subsequent controlled movement. A stalled consumer fails.

**Excluded** — No benchmark or archive implementation.

**Closure** — Merge only this change with the stated test. Attach the test result. Split unrelated defects into separate issues.

Use generated fixtures in Git. Keep private input and expected images local. No production routing by title, digest, address or call order.

One issue, one PR with its regression tests. Keep Animal Well and The Pathless compatible. Start from current origin/master in an isolated worktree.

## P3 · Rank service costs in violating gameplay frames

**Prerequisites** — #919 and #922

**Motivation** — A high per-call mean does not establish which operation caused a frame to exceed 5 ms. Rank exclusive costs on violating frames before opening optimization work.

**Diagnostics if needed** — For violations, inspect retry costs and deferred work on participating threads. Keep CPU time separate from waits and GPU elapsed time.

**Code area** — Offline per-service attribution report

**Question** — Which measured operations explain over-budget frames? Open separate optimization issues with the same workload and a correctness control.

**Merge** — Add an exclusive CPU ranking for violating complete gameplay intervals. Require verified accounting from P2. Use a proposed sample of 1,000 consecutive intervals per cache state.

**Acceptance test** — Report interval count, median, p95, max and count at or above 5 ms. Verify a synthetic slow service ranks first. Zero violations passes the target. Missing observations invalidate the run.

**Excluded** — No optimization in this merge.

**Required before closing this research issue**
- [ ] Merge the diagnostic or reproducer with its own test and attach sanitized findings from the applicable build (post-#888 for private runs).
- [ ] Create a linked GitHub implementation issue for each confirmed gap. One child = one behavior change + its regression test + one merge. Record expected behavior, failing fixture, target function, dependencies and private rerun criterion. Link an existing equivalent issue instead of duplicating it.
- [ ] Post child URLs on the parent and link each child back. Keep an inconclusive investigation open. If no gap exists, attach passing evidence and record why no fix is needed.
- [ ] Keep fixes out of this PR. Each child closes only after its regression and private rerun pass.

Use generated fixtures in Git. Keep private input and expected images local. No production routing by title, digest, address or call order.

One issue, one PR with its regression tests. Keep Animal Well and The Pathless compatible. Start from current origin/master in an isolated worktree.
