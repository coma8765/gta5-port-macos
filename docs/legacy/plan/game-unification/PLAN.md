# Game unification on macOS

> **Original design.** The [current architecture](../../../architecture/README.md)
> describes the implemented Automatic path. Use the [testing guide](../../../testing/README.md)
> to check selection changes across generated guests.

**Design baseline** · `1d0fa82` · Implementation and acceptance plan

## Decision

Build one runtime that discovers what each application needs. Use Animal Well and a second independently supplied game to test it. Adding a title should mean supplying a different source through the same launcher. When support is missing, implement a reusable capability with a small regression test.

**First deliverable** — Two different generated guests reach their own entry points and call the same service using the same launch pipeline, without loading any Animal Well recording. Work on this can start before a second commercial title is selected.

**Release goal** — The same signed build launches A → B → A in fresh sessions, from empty and warm caches. Both games independently reach interactive play through the same UI. A new build, an address table, a pre-populated title shader library or a special launch switch for B fails the unification test.

## Ownership and boundaries

| Information | Owner | Allowed use |
|---|---|---|
| Title ID, path, version and content identity | Content and storage | Display metadata, save namespaces, read-only mounts and diagnostics |
| Modules, segment ranges, entry point, relocations, TLS and initializers | Loader | Construct a checked launch plan from the actual application |
| Import identity, ABI, version and supported operations | Service registry | Select a validated provider or return a specific unsupported result |
| Memory, threads, callbacks, clocks, input, handles, video queues and fences | Runtime session | Mutable state scoped to one launch, released on stop or failure |
| Command streams, resource lifetimes, shader code and GPU capabilities | Graphics | Select translations and pipelines by supported semantics and live state |
| Known call traces, menu hashes, frame numbers and scripted buttons | Test harness | Compare results and drive repeatable tests outside normal execution |

Keep the existing loader, CPU engines, `Session`, service handlers and Metal renderer. Prefer small changes to their interfaces. Avoid a parallel emulator or per-game configuration files containing addresses, forced results or command sequences.

## Migration order

### U0 · Record the baseline and expose dependencies

Inventory each pinned assumption as a platform invariant, a supported subset, a test expectation or a compatibility workaround. Keep real safety checks, including memory permissions, allocation generations, packet bounds and callback ownership. Record a stage reached, first unmet capability and failing subsystem for every bounded run. Preserve the existing A benchmark privately.

- Inspect `experiments/live/{profile.hpp,records.hpp,start.cpp}`, `src/runtime/dt_init.cpp` and `tools/inventory.py` for fixed layouts, return sites, counts and ordering.
- Inspect `experiments/live/progression.mm`, `tools/ssh_bench.py` and `experiments/gpu/realtime_light_mask.hpp` for screenshot expectations, input injection and shader exceptions.
- Create two generated fixtures varying mapping, import order and count, callback locations and startup flow. Add negative variants for overlap, unresolved eager binding and an unsupported deferred call.

Produce both a bare static inventory and a second report using the launch registry with the same options as the run. Track unknown identity, unresolved eager binding, deferred binding, static provider match and observed execution separately. A static report always carries a backend qualification blocker. Preserve failure stage, queue, sequence, packet offset, requested memory range and shader stage when available. Report no actionable static gap when appropriate.

**Pass** · A report distinguishes static inspection, actual guest execution, GPU completion, presentation and interaction. Every pinned dependency on the first startup path has an owner and a replacement test.

### U1 · Share the launch plan

Connect `src/runtime/preflight.cpp` and `src/loader/` to one validated startup description consumed by execution. Resolve mapped intervals, entry, module initialization, relocation writes, deferred slots, stack, traps and TLS from the active image and platform ABI. Allocate host service regions around occupied ranges. Return an explicit blocker for an unsupported module or initializer. Remove dependencies on five segments, a particular main offset and an expected number of imports from the shared path.

Use generated native-format guests (ELF type 0xfe10, ABI 0x209) through the production startup and binding path, alongside the existing synthetic ELF controls. Assign exactly one initializer owner per module. A loader-owned constructor and a guest entry that calls DT_INIT must never both run it. Reject ambiguous ownership before guest execution. Test each owner using a once-only counter, an unknown prologue and an invalid initializer. A guest write after the service returns must prove control resumed. A trap alone does not pass.

**Pass** · Both generated guests execute a real service call and return to guest code. Reordering imports and relocating mappings preserves behavior. Invalid plans fail before execution. The previous pinned launch remains available only for differential testing during migration.

### U2 · Replace replay-driven execution with session state

Use the resolved binding and its lifetime in `src/runtime/dynamic_import.hpp`, `dt_init.cpp`, `session.hpp` and `src/services/`. Dispatch by module, library, symbol, version and ABI. Verify arguments and state transitions at the time of each call. Keep mandatory ordering within a service, such as registration before use, while allowing independent services to interleave. Never infer completion from reaching a known program counter.

Prioritize memory, files, threading, timers, synchronization and callbacks. Keep silent audio and a virtual pad as shared modes. Retain buffer ownership, timing, state and completion behavior that guests depend on. Defer audio output, haptics and optional integrations. Return a defined unsupported result where a truthful stub is impossible.

Require a positive thread lifecycle. Run a guest worker that writes a value, signals the parent, exits and joins. Cancel a waiting worker, then start another session and verify isolation. An exhausted-slot error is a negative control only. Mark general guest thread support blocked until the positive path succeeds.

**Pass** · Both fixtures tolerate changed legal call order. Wrong bindings, stale callbacks and unowned writes fail without side effects. A reaches video registration on the shared path. A stop during startup followed by relaunch leaves no live handles or input behind.

### U3 · Derive rendering from submitted work

Use VideoOut registration for dimensions, pitch, formats, buffers and presentation ownership. Extend `src/runtime/agc_dynamic_capture.hpp` from the actual command-buffer lifecycle. Validate the live prefix, mapped allocation, generation, submitted ranges and all referenced resources. Model draw, compute and clear-only work according to the commands present. A compute-only submission must not borrow a prior draw's authority.

Use `src/gpu/commands.cpp` and the ordered Metal path for supported packets. Keep synchronization events, wait ownership and flips distinct. Report an unsupported operation with packet location and state. Preserve the last valid evidence on rejection. Separate diagnostics from the minimum data needed by rendering.

Carry the registration and selected writer across the worker boundary in `src/macos/runtime_channel.hpp`, `src/macos/runtime_worker.hpp` and `apps/macos/RuntimeTarget.hpp`. Version the transport if its layout changes. Preserve the two-buffer 4K configuration as a regression case. A last-draw heuristic or generated-only exception cannot authorize presentation. Bind and render an indirect shader and sampled attachment identically with optional recording on and off. Declare the SMEM collector capability at build and launch, with an actionable error when required but absent.

**Pass** · Generated submissions vary resolution, buffer index, draw count and legal packet order. Rendering survives these variations. Invalid aliases and stale generations fail. Test a non-presenting compute submission, a clear-only writer, a subsequent flip to a third registered slot at non-4K resolution and a final offscreen draw unrelated to that flip. Require writes and labels to retire once, no premature presentation, and rejection of wrong queue, stale generation or mismatched registration. Real display receipts belong to the U3–U5 integration gate.

### U4 · Make shader compilation work from a cold start

Move the existing shader request and translation flow out of the gameplay-test directory dependency in `experiments/live/realtime_launch.cpp`. Reuse `experiments/gpu/realtime_shader_cache.mm` and `tools/anyps5/`. Discover shader inputs from validated stage bindings. On a miss, submit a bounded translation request, validate the result and resume or report a precise error. Cache immutable translations by executable shader content, relevant specialization and layout, compiler ABI and host target. Rebind mutable guest resources per draw.

Track the current empty-red lighting rule as an explicit exception. A shader digest and empty channel do not establish whether darkness was intended. Trace the missing producer and compare valid light, empty light and intentional blackout before retiring the rule. Do not generalize it to other shaders or mark this dependency resolved merely because a menu is visible.

Test with no index, historical frames, optimized directory, benchmark workspace or prestarted translation worker. Distinguish an absent cache from corruption. The runtime must own the compiler lifecycle or report missing dependencies. Require a first miss, verified compilation and a warm hit after restart. Cancel A during translation, start B with identical queue and sequence, then deliver the late A result. B must reject it without changing its cache.

**Pass** · Empty and warm caches agree on representative output. An unknown shader cannot reuse stale code. Rebinding at a different guest address works. Compilation failure or cancellation releases pending work. No game-specific cache is required to start.

### U5 · Separate normal play from verification

Route the CLI and macOS UI through the same session lifecycle. Keep a neutral controller until user input arrives. Move the frame 963 expectation, automatic Cross and reference hashes to explicit test drivers. Retain the repeatable A benchmark there. The runtime must allow a black intro, different menu timing, a game without a menu and arbitrary user input.

**Pass** · A generated late menu and an early colorful logo cause no unsolicited button presses. Capture and presentation use the same submitted work. Verify input press, hold, release, focus loss and cancellation. A new launch starts neutral.

**Integration after U3, U4 and U5** · Correlate real user input from a keyboard or controller with the runtime pad poll, guest state change, selected flip, GPU completion and a display receipt from the same session. A scripted test and a headless readback cannot establish interactive presentation. Exercise the normal path on an empty cache.

### U6 · Retire title-specific production exceptions

Remove pinned service ordering, fixed return locations, benchmark automation and shader-specific decisions from the normal session. Track every exception with a reproducer, removal condition and owner. Before retiring the current light-mask rule, verify a valid light, an unexpectedly empty light and an intentional blackout against independently supported semantics. Preserve Animal Well visibility and its input controls throughout migration.

**Pass** · The production exception inventory reaches zero. With any remaining exception, report the particular titles and milestones demonstrated, and keep unification open.

### U7 · Qualify two real titles and remove the old path

Use the [second-title validation protocol](../second-title/PLAN.md). Start static comparison as soon as B is available. Convert the first new blocker into a generated test and a shared capability. Record progress independently for each title. Keep compatibility claims limited to exercised scenes.

**Pass** · Three cold launches per title, each with an empty cache root and a fresh worker, 60 seconds of visible controlled play per launch, a ten-minute session with a scene transition per title, and A → B → A isolation. Check neutral versus active input, warm versus cold caches, memory growth and frame pacing. Retire the pinned execution path only after equivalent checks pass through the shared path. Keep test recordings private.

Use one UI host with fresh workers. Run cold A → B → A with independent empty cache roots and warm A → B → A with a shared cache populated by both titles. Verify misses and hits using counters. Repeat with B cancelled and with B failing. Confirm a fresh A has neutral input, isolated save storage and no inherited handles, registrations, pending writes or presented frames. Test process restart separately from same-host relaunch.

## Delivery and acceptance

| Workstream | Start | Merge gate |
|---|---|---|
| Baseline and generated guests | Immediately | U0 reports and test inputs |
| Loader and service dispatch | After U0 | U1 then U2, with reference CPU parity |
| GPU capture and shader translation | After U0 using generated inputs and existing private evidence | U3 and U4 independently, then joint live submission |
| UI, input and benchmark separation | After U0 | U5 with neutral-input and restart controls |
| Cross-title qualification | Static comparison when B is supplied | U7 after all shared paths converge |

**Animal Well regression policy** · Keep current launch arguments, silent audio, existing seeded caches and the explicit gameplay benchmark usable. Use the same source and build configuration for comparisons. Verify the four readbacks in `tools/ssh_bench.py`, the benchmark's exact menu match and Cross press/release. Exercise the existing post-menu shader variant and virtual pad paths. Confirm source integrity and session cleanup. Never update golden hashes to conceal a regression. Keep the previous path available for comparison until its replacement passes. A changed image requires independent evidence and explicit review.

Keep changes independently reviewable. Run focused generated tests per change and the serialized release suite before integration. Check skipped targets. Keep authorized game content, raw captures, shader binaries and private logs outside Git under the [project guidance](../../../SECURITY.md).

For each milestone report **pass**, **blocked** with the first concrete missing capability, or **untested** for each guest. Track the number of production decisions still based on title identity, fixed call traces, reference screenshots and shader-specific exceptions. The end target for all four counts is zero. Report frame time and throughput separately from correctness.

[Implementation status and static comparison](STATUS.md)
