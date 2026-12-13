# Parallel PS5 service development on macOS

The goal is to cover every imported function with an explicit policy, develop service families in parallel, and advance one bounded guest run at a time toward the first live game frame. This plan extends [Step 5D and Step 6 Live](../ps5-macos-platform/PLAN.md). Follow the [isolation and review process](../ps5-macos-platform/PROCESS.md) for each PR.

## Starting point

At [#36](https://github.com/coma8765/gta5-port-macos/pull/36), the offline models return from game-intent initialization and open a virtual video port. The pinned guest stores and forwards handle 1 and stops at `sceUserServiceInitialize` with priority 700. See [the recorded run and its limits](../ps5-macos-platform/STEP5D.md). The follow-up [#38](https://github.com/coma8765/gta5-port-macos/pull/38) reports reaching `scePadInit`. Verify that stop on the integrated revision before enabling a Pad handler.

The read-only VideoOut profile has **406 lazy slots, 10 bound and 396 deferred**. The deferred set contains 396 distinct module/symbol pairs across 17 modules. These counts describe one image and profile. Static imports reveal neither call order nor which functions will run. Dynamically resolved functions, GPU packets and shader operations need separate evidence.

The first milestone is to account for every deferred slot, including unknown NIDs, and preserve every existing stop. The first game frame can arrive before all services are implemented.

## 1. Run two tracks in parallel

1. **UserService.** Use #38 for the existing UserService work based on #36. Reproduce the observed call in a generated guest, check the parameter layout and priority, model session-local initialization and verify the guest return. Keep the old VideoOut stop selectable. Record the next actual boundary or precise failure. Do not assume which service follows.
2. **Inventory and registry.** Start from [the static profile probe](../../../tests/integration/live_plan.cpp), [live profiles](../../../experiments/live/profile.hpp) and [typed binding checks](../../../src/services/libc_binding.hpp). Add a read-only inventory target that explicitly selects the VideoOut profile, equivalent at this revision to `profile(true, true, true, true)`. The default probe uses a different profile. Keep its regression unchanged.

The inventory PR owns new files and its own generated tests. Agree on shared build edits before starting. Let the existing UserService PR finish its live integration first. Rebase the registry work onto that result and migrate one existing service as a behavior-preserving example.

### Inventory contract

- Emit deterministic JSON plus a CSV view grouped by module. Record build revision, profile, source digest locally, importer, slot, module/library identity, ABI, version, kind, raw symbol, NID, verified name if known, evidence, policy and owner. Preserve the original identifier even when a name is known.
- Resolve both expanded and compact preflight reports, including index zero. Count slots and distinct identities separately. Preserve repeated slots. Flag conflicting providers, ambiguous names and unmatched versions. Never choose by title ID, slot order or NID alone.
- Keep callable coverage, observed calls and verified returns separate. Report per-family totals and changes since the preceding run. Log dynamically discovered identities separately until reconciled. Store private reports and mappings outside Git. Commit the generator and original fixtures only.

**Acceptance**

Repeated scans of the same input and build agree, execute zero guest instructions and preserve the source digest. Reconcile all 406 lazy slots in the pinned profile. Synthetic tests cover duplicate slots, missing names, compact reports and two incompatible versions of one NID. Fail on unclassified slots or competing handlers.

## 2. Give every import a stub policy

Generate one registry entry per qualified identity and reuse it across matching slots. Preserve the existing deferred trap path for unknown calls. Generate no callable signature from a hash. The registry should select the most complete tested behavior available for the current profile.

| Policy | When to use it | Required behavior |
| --- | --- | --- |
| Diagnostic stop | Default for every unknown identity, signature, configuration or effect | Capture module, symbol, caller PC, slot and reason. Stop before mutation or guest return. Keep the slot deferred. |
| Error stub | The ABI and a specific unsupported or unavailable result are established | Return the documented status for that input only. Test the guest error branch and output memory. |
| Successful stub | The supported operation is provably effect-free for the observed inputs | Validate all arguments, return the established value and test the caller's next operation. |
| Session model | The caller needs state, output data or a resource | Implement the smallest coherent behavior with checked memory, ownership, lifetime, failure and teardown. Label modeled assumptions. |
| Implemented service | The supported contract and its edge cases have independent evidence | Replace the stub behind the same identity and rerun its caller and isolation tests. |

Use stubs wherever these criteria allow. A no-op success is inappropriate for allocations, locks, file writes, GPU completion, presentation or user identity. Never create a handle without backing state or report work that did not complete. Unknown input variants still stop. Keep eager data relocations on the loader's existing validation path.

**Acceptance**

Every deferred identity has a diagnostic fallback. Callable entries require an explicit signature, evidence, allowed inputs, return convention, side effects and tests. A summary must distinguish “396 policies assigned” from “396 calls implemented.” Reject accidental duplicate registrations and trap collisions. Preserve existing trap IDs, budgets and opt-in startup modes.

## 3. Divide the backlog among seven owners

Use a separate branch, worktree, test fixtures and build directory per owner. Counts are the #36 snapshot. Recompute them when changing profiles. Split large families into reviewable PRs by behavior.

| Owner | Deferred slots | Scope and first independent deliverable |
| --- | ---: | --- |
| Integration | — | Own registry composition, trap allocation, session dispatch, live profiles, CLI/UI modes, shared CMake and the bounded run. Publish the inventory and one example adapter. |
| System | 10 | UserService 2, SystemService 4, GameIntent 2, Sysmodule 1, RTC 1. Start with the observed UserService call and restart isolation. |
| libc and kernel | 83 | libc 67, kernel 16. Group known memory, time and synchronization operations. Test guest bounds and failure atomicity before activation. |
| AGC | 210 | Classify library entry points separately from GPU packets. Build generated command/state fixtures and reject unknown operations at the exact offset. |
| Driver and display | 45 | AGC driver 43, VideoOut 2. Reuse [#37](https://github.com/coma8765/gta5-port-macos/pull/37) for generated display work once merged. Test registration, slot reuse and ordered flips against the existing port. |
| Audio and input | 24 | NGS2 14, AudioOut 4, Pad 6. Prioritize a generated Pad initialization fixture for the candidate stop in #38. Then test invalid handles, output bounds and teardown. |
| Data and dialogs | 24 | UniversalDataSystem 12, SaveData 8, SaveDataDialog 3, CommonDialog 1. Start with isolated temporary storage and verified offline outcomes. Preserve real saves. |

Each subsystem owns its files under `src/services/` or `src/gpu/` and its own tests. Hand the integrator a descriptor, handler, evidence and generated fixture. Only the integrator edits shared routing in `src/runtime/session.*`, `src/runtime/dt_init.cpp`, `experiments/live/profile.hpp` and `experiments/live/start.cpp`. Coordinate any temporary ownership transfer explicitly. With fewer agents, prioritize integration, System and the observed blocker. Queue the remaining families.

## 4. Activate and verify one boundary at a time

1. Select the first observed stop. Match the full typed provider, call site, argument registers, guest ranges and return frame. Keep image-specific observations in the experiment or tests.
2. Run generated success, unsupported input, wrong binding, malformed memory, cancellation, budget exhaustion and restart cases. Verify registers, output bytes, guard bytes and session state. Rejected calls must have no unintended effects.
3. Enable the reviewed handler in an opt-in profile. Resume through the guest return under the original deadline and dispatch budget. Preserve the previous profile for comparison. On mismatch disable that activation and retain the failing event.
4. Test the merged candidate in separate [Release builds](../../../README.md#build-and-test) with CPU on and off. Record passed, failed and skipped tests. Include existing generated startup and replay regressions. The integrator alone performs qualified private runs with read-only input and checks the digest after teardown.
5. Publish the observed return, next stop, remaining counts and evidence limits in the PR. Prioritize that next stop across the parallel backlog. Keep performance qualification separate from startup progress.

**Acceptance per activation**

The expected result is consumed by guest code, previously verified milestones still pass, and the next event is reproducible. A diagnostic stub earns inventory coverage only.

## 5. Hand off to graphics

Coordinate with the [submission bridge in #39](https://github.com/coma8765/gta5-port-macos/pull/39). Its proposed PS5S format keeps submission attempts separate from retired PS5G frames. Reuse the bridge after review.

At the first real submission, record the queue, caller, resource ranges, versions and synchronization privately. Check whether the [generated capture format](../../../experiments/gpu/README.md#generated-submission-capture-and-offline-replay) can represent it faithfully. Extend and version the format when required. Replay offscreen, reduce the first divergence to a generated regression, then connect a fresh submission to the registered display buffer and confirmed presentation.

Keep [direct Metal](../../../experiments/gpu/compare/README.md) for the current workload. Repeat the comparison when real workloads, larger targets or asynchronous frames justify it. Report capture, replay, live presentation and sustained performance separately. The live milestone requires a running guest's own draw to reach the window through a verified flip.
