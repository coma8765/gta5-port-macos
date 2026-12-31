# Animal Well on Apple silicon — first playable session and platform performance

> **Original title milestone.** For later [playability evidence](../../../STATUS.md#reported-results)
> and the [shared launcher](../../../user_interface/README.md), use the current guides.

## Goal and starting point

A user selects their own readable Animal Well image in the macOS app, sees the game's menu, starts a new game and controls the character. The same launcher must stop and start a fresh session without a process restart of the UI. Use the existing platform libraries. Keep title-specific addresses and revision checks in the validation profile.

This is the execution plan from master `79278dd` (#90) through the first playable session. It takes precedence over older launch checkpoints for this work. Earlier plans retain the history and broader compatibility goals. A larger future title such as GTA VI is a reason to test scalability. Its execution and compatibility remain unverified.

| Evidence at #90 | What remains open |
| --- | --- |
| The recorded private run joined 16 workers, set up shaders and entered the update callback. It reached a 36-byte copy from application storage at dispatch 101,866. | Confirm what stops this run and verify the copy's return. Dispatch counts can change with scheduling. |
| The guest recorded queue reset, flip and register packets. The runtime can capture a checked single draw command buffer (DCB). | No live submission has been observed. A recorded flip supplies no evidence of completion. |
| Release passed 100/100 tests. Generated Metal frames and offline replay work. | No confirmed guest frame, menu, responsive gameplay or real-time performance. |

**First playable acceptance.** On three fresh launches, use the same UI path and reach a game-generated menu. Start a game, move left and right, release to stop and perform a jump. Observe corresponding guest pad reads, state changes and new presented frames for at least 60 seconds per run. Compare against neutral input. Stop, restart and verify no held controls or stale frames. Record elapsed time and frame pacing even if slow. Sound, persistent saves, hardware vibration and a second title can follow unless a verified dependency blocks this path. Report slow interactive runs separately from real-time qualification.

## Architecture and ownership

```text
Read-only content -> ELF loader -> guest address space, imports and TLS
                                          |
                               x86-64 execution interface
                              /                          \
                  checked reference            ARM64 DBT + code cache
                                                optional AOT hot blocks
                              \                          /
                               session and guest scheduler
                               /                         \
             native ARM64 system services             AGC submission
             pad, clocks, file and audio                 |
                                           ordered command decoder
                                         /                         \
                          parallel shader compilation      resource preparation
                                         \                         /
                                          ordered Metal encoding
                                          direct or indirect draws
                                                     |
                                       Apple GPU -> display and flip
                                                     |
                              completion and ownership back to session
```

CPU, services and GPU share a versioned memory model throughout. Unified memory does not remove the need for synchronization. The loader supplies guest addresses and permissions. Only the mapping owner translates addresses to host storage. Keep resource identity, subrange, allocation generation and write version across submission, GPU use and retirement.

| Parallel owner | First reviewable change | Boundary |
| --- | --- | --- |
| A · Runtime | Reproduce the update stop, validate the next return and publish the next blocker | `experiments/live`, `src/runtime/dt_init.cpp`, `src/services` |
| B · Graphics | Reduce generated context, shader and user-config register writes into a draw description | `src/gpu/commands.cpp`, `src/gpu/bridge.cpp`, `tests/gpu` |
| C · Metal | Translate a minimal generated shader pair and sample a verified texture offscreen | `src/gpu/shader`, Metal rendering code and generated tests |
| D · CPU | Record baseline costs and compare one translated hot block with the reference backend | `include/ps5/cpu.hpp`, `src/cpu`, `experiments/cpu` |
| E · App | Exercise completion, flip, presentation, cancellation and input with generated frames | `src/macos`, `apps/macos`, `tests/macos` |

Start all five now in isolated branches. A owns changes to live call registration and the ordered startup sequence. B owns the shared draw description and capture format. Agree on a generated fixture and its expected state before B and C diverge. E can use that fixture until live output arrives. Integrate each change against current master. Keep experimental CPU and encoding paths independently selectable.

## First engineering experiments

Start with [the five implementation assignments](TASKS.md). Each gives a file scope, test inputs, execution commands and a decision for the next PR. Recheck the pending branch evidence before assigning runtime work.

| Priority | Work to start | Acceptance evidence |
| --- | --- | --- |
| P0 · Runtime | Verify the current copy and continue to a live submission | Reproducible service return or a precise blocker, then a private capture |
| P0 · Graphics | Build the ordered PM4 reducer and typed shader front end | Two generated draws preserve distinct state. A small translated shader pair produces verified pixels. |
| P0 · Parallel feasibility | Compare a generated Mach-O worker under Rosetta and a single ARM64 translated block. Compare a small SPIR-V path with direct Metal. | Correctness matrix and comparable timings for each available candidate. Neither experiment gates the first live capture. |
| P1 · Reuse | Deduplicate state, prepare shader variants asynchronously and track resource residency | Identical draws and output under reordered compilation, alias writes, eviction and restart |
| P2 · Profile-driven optimization | Precompile stable CPU blocks and batch compatible indirect draws | A repeatable gain on a representative workload with a tested fallback |

Use [the graphics implementation guide](GRAPHICS.md) for record layouts, shader variants, synchronization and generated cases. Use [the execution and performance guide](EXECUTION.md) for CPU experiments, service contracts, trace fields and regression decisions. These are proposed changes. The evidence table above records what already works.

## Critical path to the MVP

Merge the first runtime continuation independently. Run generated decoder and Metal tests while waiting for a live capture. A capture unlocks private replay. A reproducible draw and a tested session queue unlock live presentation. Input can be developed earlier, but only the final live run qualifies gameplay. Promote CPU optimizations independently at any stage when they pass the checks below.

### 1. Advance the existing session to a real submission

1. Run the qualified Release profile below. Record the actual stop reason, import or instruction, caller, active thread, memory ranges and remaining budget. Distinguish qualification failure, timeout and a missing implementation.
2. For the 36-byte copy, check the call ABI, source lifetime, destination extent, overlap rules and expected return. Exercise valid, invalid and boundary cases with generated data. Reuse the existing copy service when its contract matches. Keep observed addresses and lengths out of generic dispatch.
3. Repeat at the next stop. Use a successful stub only for established effect-free operations. Model stateful operations and documented errors explicitly. Unknown effects stop before mutation. Keep cancellation, source integrity and existing launch limits active. If a limit fires, profile the work and justify any renewal with measured progress.
4. Verify the actual submit binding, slot, call frame, queue, command count and readable ranges. If a different submit form appears, add a separately tested adapter. Preserve raw commands on decode failure. Never synthesize a successful submit or fence.

**Pass** when a live submission has a recorded caller, queue, sequence and exact command words in a private PS5S capture. A missing resource is a separate replay blocker. Reduce the first unsupported operation to a generated regression.

### 2. Reconstruct one draw and replay it offscreen

1. Extend the existing register inspection in `src/gpu/commands.cpp` with ordered state updates. Merge split direct and indirect writes, preserve untouched registers and apply resets. Snapshot immutable state at each draw, including shader bindings, render targets, viewport, scissor, topology, blend state and resource versions.
2. Validate shader header and code identity, texture layout, pitch, tiling, format, mip levels and aliases. Respect all prior clears, copies and barriers needed by the draw. Reject missing or stale inputs with the packet offset and range. Extend PS5S with a versioned state prefix if a submission depends on prior work. Retain old replay support.
3. Translate only the observed instruction and resource subset through a typed intermediate representation into Metal shaders. Start with direct Metal encoding. Test shader math, interpolation and texture reads against independent generated expected values. Run the small SPIR-V comparison in parallel. Expand it beyond the fixture only if it resolves a measured coverage or compilation bottleneck.
4. Replace the synthetic-only dependency on `decode_triangle` in `src/gpu/queue.cpp` for live draws. Keep synthetic fixtures as regression controls. Replay the private capture offscreen twice. Compare state, resource identities and pixel results, using exact integer checks and explicit per-format float tolerances.

**Pass** when the first guest draw produces the expected offscreen output and invalid fixtures reject deterministically. Preserve a clear distinction between a decoded draw, an offscreen render and a displayed frame.

### 3. Present a real frame and resume the guest

1. Keep the diagnostic capture-and-stop mode. Add a live path that moves the temporary queue and fixed sequence in `src/runtime/bounded.cpp` into session-owned state. Assign increasing sequences per queue. Resume the checked guest continuation on acceptance only when the guest ABI permits it. A blocking wait yields to the scheduler.
2. Track submission acceptance, GPU completion, requested flip and actual presentation separately. Match the registered display buffer, version and flip to completed rendering. Handle a flip recorded before submission. A missing drawable or cancelled session cannot earn presentation credit.
3. Connect the worker to the existing AppKit viewport with bounded backpressure. Retain buffers until consumers retire them. Keep Metal completion callbacks independent of guest execution. Reject stale callbacks after Stop or restart. Test failed submissions, reordered completion, buffer reuse and a blocked display.

**Pass** when a fresh live run correlates guest draw, queue sequence, buffer generation, completed GPU work, matching flip and confirmed window presentation. Then show 120 consecutive guest frames with advancing sequences and no replay substitution. A still scene may repeat pixels.

### 4. Reach the menu and demonstrate control

Feed timestamped keyboard or controller state through the session pad used by actual guest reads. Preserve button edges and clear held input on focus loss, disconnect, cancellation and restart. Verify the menu responds to Start, then run the first playable acceptance sequence. Use session-local storage for a new game until persistent storage is required. Report silent audio honestly.

**Pass** when all three runs meet the acceptance criteria. Record the first unmet condition on failure. Keep the next task scoped to that condition.

## Performance work that starts now

### CPU translation and code reuse

1. Keep the checked, serialized Unicorn backend as the reference and fallback. Profile guest block frequency, service crossings, scheduling and memory work separately. Prioritize the largest measured cost. Separate startup decoding from steady frame time.
2. Implement an optional x86-64 to ARM64 dynamic binary translator (DBT) behind the existing CPU interface. Start with one hot basic block and an explicit exit to the reference engine. Preserve guest PC, flags, SIMD lanes, MXCSR, TLS, fault order, dispatch accounting and cancellation at exits. Unsupported instructions exit before side effects. Compare complete state and dirty memory at every boundary on generated traces.
3. Cache translated blocks by guest code identity and page generation, guest mode, host features, translator version and compilation options. Unlink stale branches on write, remap or permission change. Respect host executable memory policy. Test changed code at a reused address and fallback on unsupported hosts.
4. Add block linking and native ARM64 service calls after state equivalence passes. Keep observable guest memory effects and call ordering. Qualify x86 ordering, atomic operations, waits, wakeups and TLS before running guest threads concurrently. Parallel compilation can proceed independently.
5. Consider ahead-of-time (AOT) compilation of stable, frequently executed blocks only if cold translation is material. Use the same semantics and invalidation rules as DBT. Persist local versioned artifacts only after validating relocation across sessions. Never require a per-title executable. Run the Rosetta feasibility checks early. Require mapping, fault and TLS correctness before considering it for guest execution.

**Promotion rule.** Require zero differential mismatches, 20/20 cold launches, 100/100 cancellations within 100 ms each and 100 correct seeded schedules. Use the fixed tick from `experiments/cpu` with 100,000 branches seeded by `0x51a7`, 16,384 packed additions, a 512 KiB copy and 64 ordered callbacks. Verify every result. Run 100 warm-up ticks and three batches of 1,000. Measure single and paired contexts separately. Forced process termination does not demonstrate resumable interruption. Worst-batch p95 CPU plus services must be at most 10 ms. Profile and retest once up to 16.67 ms, then keep slower candidates experimental. Recheck representative live workloads before changing the default. A faster microbenchmark alone cannot qualify a backend.

### GPU throughput and unified memory

- Keep the command decoder ordered. Run independent shader compilation, pipeline creation and resource conversion on bounded workers. Deduplicate concurrent requests. Key caches by shader bytes, specialization, resource layout, target formats, device family and compiler version. Only submit in dependency order. Required work cannot be skipped on cache misses.
- Use shared backing for compatible CPU-visible resources and explicit conversion for tiled or incompatible data. Track dirty ranges and aliases. Compare costs of shared and GPU-private storage on the target Mac. Preserve immutable diagnostic capture without copying a full submission on every production frame.
- Start with two frames in flight and cap retained bytes. Compare one, two and three on the same workload. Apply backpressure before recycling buffers. Measure CPU encoding and GPU time separately, including stalls, memory pressure and input latency.
- Compare direct encoding with Metal indirect command buffers for repeated compatible draws. Enable indirect encoding only on supported devices when output matches and measured frame time or CPU encoding cost improves without worse pacing. Keep direct encoding for small or unsupported workloads. Never reorder across dependencies.

### Performance acceptance and rollback

Use the same Mac, OS, Release settings, scene, checks and input trace for each comparison. Record cold launch to first frame separately from warm execution. Measure three runs of at least 1,000 presented frames after warm-up. Report p50, p95, p99, deadline misses, peak resident memory, bytes copied, translation cache hits, compilation stalls and input-to-presentation latency. Report the worst run as well as the median.

Let T be the measured guest display period. Use 16.67 ms provisionally for 60 Hz until cadence is established. Target p95 CPU plus services ≤0.6T, p95 GPU execution ≤0.8T and ≥99% of frames ready by their deadlines. CPU and GPU may overlap. Measure end-to-end deadlines independently. Any correctness regression blocks promotion. If p95 frame time or peak memory regresses by more than 5% on repeated runs, investigate and keep the prior default until explained. The MVP can remain functional below real-time speed.

## Verification and handoff

Run from the repository root with a qualified CPU-enabled Release build, the configured decoder and an authorized, readable local image in `SOURCE`. Keep images, keys, guest bytes, captures, traces and generated code caches out of Git. Use original generated fixtures for shared tests. The following commands describe the current diagnostic path.

```sh
cmake --build build --parallel
ctest --test-dir build --output-on-failure
build/ps5_live "$SOURCE" --prepare-launch
run=$(mktemp -d)
build/ps5_live "$SOURCE" --execute-launch --capture-submission "$run/first.ps5s"
```

Inspect the JSON even on exit 1. A saved capture can coexist with an unverified launch. Check `source_unchanged`, `reason`, `dispatch_count`, `graphics_submission` and `capture_file`. Only run the replay command if `capture_file` reports `saved`. Run the UI smoke check in a desktop session.

```sh
build/experiments/gpu/gpu_replay "$run/first.ps5s" --diagnose
build/apps/macos/ps5_ui.app/Contents/MacOS/ps5_ui --smoke-launch "$SOURCE"
```

The smoke check covers cancellation and restart. For live credit, exercise the actual window and verify the presentation chain. Each PR records the tested revision, fixture or private profile, exact checks, highest observed milestone, first failure and next owner. Report performance changes against the same workload. Keep the #90 planning estimate of 58% as historical context. Advance it only with new evidence and show changes in percentage points.

After MVP, validate a ten-minute session, an area transition, audio timing and save/relaunch isolation. Run A → B → A with a second independently supplied title through the same loader, CPU, services and renderer. Select implementations by ABI, capabilities and observed state. Keep title identifiers out of execution and rendering decisions. Claim multi-title support only after the second title independently reaches its reported milestone.
