# Qualifying a third application on the unified runtime

> **Historical proposal.** The named workload and proposed milestones
> do not establish compatibility. Check [reported results](../../../STATUS.md#reported-results)
> and use [AGENTS.md](../../../../AGENTS.md) for current work.

The private workload is GTA VI. Production behavior must be derived from the guest ABI, metadata, capabilities and submitted work. Never select a handler by title, digest, address, archive name or frame number. Keep private images, logs and input scripts outside Git.

## First visible frame on the unified runtime

Research baseline `09f01bac` after #1117. This is an implementation plan. No execution of the supplied guest on this revision has been verified. The previous application acceptance on `aacf66a2` predates the default-route change.

**Scope.** Improve the existing project in place. Use the same checkout, CLI, macOS application, session, CPU runtime, service catalog, GPU queue, shader tools, Metal renderer and tests. No extra worktrees, forks, alternate source trees, title flags, custom asset loader or fallback renderer. Keep one issue with its tests under one owner. Use generated inputs in Git and private evidence outside Git. The phases below are verification gates, not a new set of issues.

**Finish line.** A cold shared launch must retire a guest-produced display surface containing recognizable content and show the same surface in the macOS window. Record the first varied candidate separately from the first reviewed frame. A recognizable splash qualifies. A solid fill of any color, padding, stale pixels, a diagnostic overlay or an isolated loader mark does not. Keep the earliest candidate and adjacent observations for review. A menu, player control, streaming and performance measurements are later work.

### Implementation ownership

[Parent #1143](https://github.com/coma8765/gta5-port-macos/issues/1143) tracks the first frame. The linked changes can be tested independently in the existing project. They are necessary controls and do not by themselves establish that a private guest reached the display.

| Issue | Current work | Evidence for review |
|---|---|---|
| [#1144](https://github.com/coma8765/gta5-port-macos/issues/1144) | Module identity across chunks | Reject same-size replacement without returning mixed bytes |
| [#1145](https://github.com/coma8765/gta5-port-macos/issues/1145) | Startup inventory | Distinguish preparation failures and deferred calls without dispatch |
| [#918](https://github.com/coma8765/gta5-port-macos/issues/918) | Mapping lifetime | Relocated controls and existing offline evidence, with unknowns explicit |
| [#1146](https://github.com/coma8765/gta5-port-macos/issues/1146) | Archive streaming | High-bit offsets, short reads, completion and failure atomicity |
| [#1147](https://github.com/coma8765/gta5-port-macos/issues/1147) | Frame evidence | Retired-slot identity and visible RGB across repeats and changes |

For this cycle use existing regression tests and small generated fixtures only. Check CI before merge. No game execution or benchmark is part of these tasks. Steps requiring private execution below are future acceptance criteria, outside this cycle.

### Evidence and priorities

| Observation | Consequence |
|---|---|
| The supplied parent contains `app0/` and `source/`. All 208 listed paths resolve. 205 asset sizes match. All three executable/module sizes differ from the supplied inventory. | Pass the parent to the existing split reader. Confirm the intended module set and pin the actual files privately. Size differences alone establish neither corruption nor compatibility. |
| The main file is a 195,234,072-byte x86-64 ELF, type `0xfe10`, with 14 program headers. The three supplied ELF files total 205,117,065 bytes. | Within the 256 MiB module-read budget by size. Check actual page reservations, permissions, TLS and guard collisions separately. |
| Main image only: 54 needed entries, 57 library tags, 621,613 relative relocations, five GLOB_DAT and one absolute relocation for data, plus 730 PLT slots. Five data references belong to libc and one to the kernel. | Reuse compact relocations. Check six object bindings and CRT first. Counts describe references, not missing functions. Do not implement 730 services speculatively. |
| The inventory describes about 540.71 GiB of logical files. A single archive exceeds 188 GiB. | Preserve bounded random reads, 64-bit offsets and completion ordering. Avoid scanning the full asset payload or unpacking a second copy. |
| Historical run 104 recorded a fixed 64 KiB GPU-only map rejected for physical overlap below the byte budget, followed by a checked failure and INT 0x41. A saved sample was black. | #916 and #888 are closed. [#918](https://github.com/coma8765/gta5-port-macos/issues/918) is ready. Neither the current failure nor the first frame's position relative to this event is known. |

### Execution order

~~~mermaid
flowchart TD
    A[Verify inputs and typed admission] --> B[Cold common session with retirement observation]
    B --> C{Earliest missing evidence}
    C -->|CPU or import| D[Repair shared ABI or execution]
    C -->|Map conflict| E[Reconstruct lifetime under #918]
    C -->|Read or wait| F[Verify range and completion]
    C -->|GPU submission| G[Check packet order, bindings and Metal execution]
    C -->|Retired surface| H[Check active pixels and presentation]
    D --> B
    E -->|Proven fix or valid control| B
    F --> B
    G --> H
    H -->|Clear or incomplete| C
    H -->|Reviewed guest content| I[Cold reproduction and regression checks]
~~~

**1. Prove loader admission without executing guest instructions.** Use the existing Release targets with the current source, never a probe left over from another revision. Set `ROOT` to the parent described above and `BUILD` to the existing build output. Keep reports local.

~~~sh
PS5_IMPORT_REPORT=1 "$BUILD/ps5_inventory_probe" --startup "$ROOT"
"$BUILD/ps5_live" "$ROOT" --prepare-session
~~~

- Compare `experiments/live/startup_inventory.hpp` with `scoped_live.cpp` preparation. The probe loads libc conditionally and the session requires it. If they disagree, share the validation in place and preserve the first typed rejection instead of a generic inventory failure. Record module, library, versions, NID, kind and eager/deferred status.
- Check `src/loader/module.cpp` and `mapping.cpp` for compact relocation accounting, `src/runtime/module_read.hpp` for 64 MiB chunking, and `experiments/live/scoped_entry.hpp` for page rounding, the reserved zero-permission tail, initial environment and TLS. Verify backing, size, alignment and lifetime of data symbols. Never bind an object as a function.
- Test the split root with generated modules, conflicting names, a replaced module between reads, missing libc, malformed relocations and missing object backing. Where required, pin identity across all chunks using the existing content interface. A successful prepare and explained deferred slots are the exit gate. Preparation alone says nothing about frame output.

**2. Observe the earliest divergence.** Before the first authorized run, enable the existing retirement observer and check that both automatic and indexed shader tools are available. Use the normal `ps5_live "$ROOT" --auto` or the equivalent Automatic app route. Use the session's window option for presentation. Record build and input identity, actual CPU backend, native admissions, first import failure, last successful I/O and mapping transition, queue/sequence, first GPU submission, successful retirement and display slot. Stop at the first actionable error or reviewed frame. Observe from startup because a useful frame may precede a later trap.

- Keep the host worker → generated ARM64 graph → direct edges and eligible services route. Use checked FEX for unsupported continuations, preserving registers, flags and precise guest PC. Park on actual waits. Verify native owner counters separately from backend selection. Generate any private owner data from the matching image using [the existing tooling](../../arm-native.md). No borrowed title admissions or startup coverage target in this milestone.
- For long deterministic failures, use [existing checkpoints](../../scoped-checkpoints.md) only where compatible. Diagnostic checkpoints use Unicorn. Save after initialization, before a proven import or after a successful submission. Compare guest call and command prefixes before relying on restore. Respect mode restrictions, including large mappings. Recapture on incompatible source, bindings, state or epoch. Cold reproduction remains mandatory for acceptance.
- First-submission stop and capture-only stop are separate diagnostics. Neither proves a write, flip or presentation. No skip-draw options for acceptance.

**3. Resolve the observed CPU, service or memory fault.** Work only on a reproduced failure. Add the smallest generated regression first.

| Evidence | Existing implementation and required proof |
|---|---|
| Physical overlap | Use #916's non-Release build option and runtime `PS5_TRACE_SCOPED_MAP=1` together. In `src/services/scoped_map.hpp` correlate reservation, allocation generation, virtual/physical intervals, permissions, split, unmap, release result and first reuse. Replay at two relocated bases and add an adjacent control in `tests/services/scoped_map.cpp`. |
| Prior owner ended | If proven, correct stale view retirement in the existing release path. Preserve unaffected slices and outstanding GPU references. Failed transitions must leave state unchanged. |
| Both views live | Confirm platform semantics before changing policy. Only a proven legal alias may share one UMA backing with independent permissions, lifetime and consistent checkpoint restore. Otherwise keep rejection and trace the earlier incorrect request. Do not suppress INT 0x41, force success or raise the budget. Keep #918 diagnostic and link only demonstrated implementation defects. |
| Rejected import or unsupported CPU operation | Extend the exact typed provider in `provider_catalog.hpp` and its installed dispatcher, or the existing CPU lowering/fallback. Cover return values, memory writes, errors and worker wakeups. Batch related calls only when exercised. Optional audio or online features may use existing documented offline behavior. Never fabricate successful reads, synchronization or graphics. |
| Stalled archive read or worker | Follow the existing directory reader and scoped APR path from request to destination generation, bytes, completion notification and consumer wakeup. Extend `tests/content/split.cpp` and `tests/services/scoped_apr.cpp` with sparse high offsets near 200 GB, distinct low-offset sentinels, EOF, replacement and cancellation. Preserve checked limits and avoid full-archive reads. |

Exit when the minimized tests pass and the same guest work advances beyond the original divergence. If overlap is absent, follow #918's two clean progression controls rather than editing mapping policy.

**4. Execute the first display-producing dependency chain.**

1. In `experiments/live/scoped_queue.hpp` and `scoped_live.cpp`, distinguish register setup, releases, chains, copies, compute, automatic and indexed draws. Follow offscreen producers through acquires to the displayed consumer. Keep packet offsets, shader registration, current register snapshots and owned operand extents together. A compute-only submission can legitimately have no flip.
2. Reuse `scoped_resources.hpp`, `scoped_ordered_indexed.hpp` and the existing shader exporters. Preflight the automatic library and its request/exporter/store settings. For indexed compilation verify `PS5_INDEXED_FIRST_DRAW`, `PS5_INDEXED_SPIRV_VAL` and `PS5_INDEXED_TRANSLATE_STAGE` point to compatible tools. A missing tool, cache miss, absent guest range and unsupported shader are distinct results. Never substitute another shader.
3. If evidence shows an unsupported layout, capture the exact program, descriptor ranges, target format, pitch, compression state and producer writes before extending the shared decoder. Check actual limits against the observed target. Never infer resolution or reuse another title's packet assumptions. Preserve UMA-only ownership, checked barriers, ordered Metal completion and transactional publication. No DMA or CPU replacement rendering.
4. Extend generated `runtime.session_graphics`, `runtime.ordered_color` and scoped resource/submit tests. Verify downstream pixels after draw → compute → draw, no early flip, and no visible writes on a missing barrier, stale binding or invalid range.

**5. Prove visibility and finish.** Reuse `scoped_readback.hpp` with `PS5_SCOPED_READBACK_DIR` set to a fresh private location. Use changed-frame capture for bounded storage and keep a sequence record for duplicates. If coverage is incomplete, extend the existing common retirement callback across work kinds. Do not add a second capture loop.

- For each retired sequence associate queue, submission, registered handle, slot, dimensions, pitch, format and visible RGB digest. Ignore alpha and padding. Record the previous frame, candidate and next observation or a repeat of the same surface. Compare the displayed window content with the same retired surface. A dump alone proves readback only.
- Test black, solid yellow, padding-only differences, a small loading indicator, stale slot reuse, a dark but recognizable image and a repeated valid frame. Review the image privately. A color-count threshold or varied-flip checkpoint alone cannot establish success.
- Reproduce from clean startup with diagnostics disabled except bounded evidence collection. Verify source integrity and zero specialized routing attempts. Run the affected generated regression tests and existing shared launch/window tests. Retain prior Animal Well references and Pathless compatibility tests. Report unrun live controls explicitly. Never promote the earlier Animal Well results to evidence on a changed binary.

**Schedule.** Input inventory and generated readback controls can proceed independently. Only one session should collect private guest evidence. Gate fixes on the first observed divergence and re-evaluate after each verified change. Defer #920–923, gameplay, performance work and benchmark runs beyond this first-frame milestone. Do not reopen #887 or require #941 as a blanket dependency.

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

One issue, one PR with its regression tests. Keep Animal Well and The Pathless compatible.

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

One issue, one PR with its regression tests. Keep Animal Well and The Pathless compatible.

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

One issue, one PR with its regression tests. Keep Animal Well and The Pathless compatible.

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

One issue, one PR with its regression tests. Keep Animal Well and The Pathless compatible.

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

One issue, one PR with its regression tests. Keep Animal Well and The Pathless compatible.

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

One issue, one PR with its regression tests. Keep Animal Well and The Pathless compatible.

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

One issue, one PR with its regression tests. Keep Animal Well and The Pathless compatible.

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

One issue, one PR with its regression tests. Keep Animal Well and The Pathless compatible.
