# Second-title validation protocol

> **Original two-title protocol.** For current evidence and the difference
> between a generated A → B → A check and a live run, see
> [project status](../../../STATUS.md#what-works-in-the-code).

The [game unification plan](../game-unification/PLAN.md) owns implementation order and acceptance. Use this checklist to collect evidence for an additional title. A second title can be inspected in parallel with shared platform work.

**Baseline** · `1d0fa82` · Planning only · Second title and version pending

## Goal and scope

Use one build to launch Animal Well (A), a second independently supplied title (B), then A again. The first engineering milestone is a bounded run of B that reaches its own startup code and reports the first unsupported operation precisely. The first user-visible milestone is a game-generated frame presented in a window. Playability requires independent evidence of control.

For the fastest first attempt, choose a small offline single-player game with a local start path, simple controls and modest rendering requirements. If several games are available, compare static reports first. Prefer fewer unsupported startup dependencies over smaller file size. A visually simple game can still depend on a complex engine. Keep network accounts, audio output, persistent saves, haptics and performance tuning out of the initial milestone unless the guest needs them to advance.

## 1. Establish the gap before writing a new launcher

Use a local authorized application directory or a source image supported by the existing content reader. Keep originals read-only. Keep private reports, captures, cache files and game content outside Git. Follow [the project guidance](../../../SECURITY.md).

Build the static inspection tool from the same revision for both applications. Use the [build prerequisites](../../../../README.md#build-and-test). Set `SOURCE_A`, `SOURCE_B` and an absolute private output directory `PRIVATE` before running these commands from the repository root.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target ps5run --parallel 4
mkdir -p "$PRIVATE"
build/ps5run inspect "$SOURCE_A" --json > "$PRIVATE/a-inspect.json"
build/ps5run check   "$SOURCE_A" --json > "$PRIVATE/a-check.json"
build/ps5run inspect "$SOURCE_B" --json > "$PRIVATE/b-inspect.json"
build/ps5run check   "$SOURCE_B" --json > "$PRIVATE/b-check.json"
```

Review the JSON even when a check returns a blocked result. Both commands are static. The existing generated fixture B returns `executed=false` and `backend_unqualified` on check. That fixture is unrelated to the second game. Record the first concrete content, mapping or binding blocker separately from backend qualification.

Produce a private comparison with module types, entry and load ranges, relocations, dependencies, initializers, TLS needs, required startup writes, deferred imports and unresolved identities by library and version. Classify each item as supported, required before entry, deferred until first use, or unknown. A deferred import count alone cannot predict whether the game boots.

**Exit** · The bare and registry-qualified reports are reproducible. If a concrete gap appears, add a generated regression. Otherwise record that static inspection found no actionable gap. If B is unreadable or unsupported, stop at the content boundary and report the input requirement.

## 2. Make startup independent of the original recording

| Current coupling | Engineering change | Acceptance test |
|---|---|---|
| `experiments/live/start.cpp` checks five segments, a specific initializer and binding set, and a fixed main offset. | Build a launch plan from loader metadata and validated guest startup flow. Allocate guest stacks, traps and service regions around mapped segments. Identify transitions through ABI evidence. | Two generated programs with different layouts, entry points and import orders run through the same planner. Collisions and malformed mappings fail before execution. |
| `experiments/live/profile.hpp`, `records.hpp` and `tools/inventory.py` encode known addresses, call order and inventory totals. | Keep the pinned profile as a regression oracle. Bind shared handlers by module, library, version, symbol and ABI. Discover allocations and callbacks from successful guest operations. | Permuting slots or relocating a fixture preserves behavior. An unsupported eager binding stops before entry and a deferred one stops at first use. |
| CPU and service fast paths may assume known callers or buffer sizes. | Start with the checked CPU path. Enable an optimization only when its predicates hold and reference state agrees. | Compare registers, memory effects, callback order and return values before enabling acceleration for B. |

Keep the current A path runnable throughout migration. Do not copy A's address table for B or remove ownership checks to get past a guard. The shared path must eventually pass both titles without selecting behavior by title ID.

## 3. Boot in bounded increments

1. **CPU and loader** — Extend `src/loader`, `src/cpu` and `src/runtime` for the relocation, initializer, TLS, instruction and exception cases B actually exercises. Enforce time, instruction and memory limits. Record module-relative PC, failure stage, last completed service and guest thread for each stop.
2. **Services** — Prioritize memory, heap, file access, module loading, clocks, thread scheduling, synchronization and callbacks. Add a missing import only after confirming argument widths, outputs, error codes and side effects. Exercise invalid pointers and partial failures.
3. **Optional services** — Reuse silent audio with correct buffer ownership, timing and completion. Use a virtual standard pad with deterministic press and release. Stub cosmetic features only when the ABI permits it. Never report a completed wait, successful save, authenticated session or finished GPU job without the corresponding state. Use isolated temporary save storage if needed.
4. **Progress** — Re-run to the next distinct stop. Detect repeated waits and log the missing producer. Stop at the first real video registration and graphics submission. Avoid spending time on uncalled APIs.

**Exit** · A fresh B launch executes guest code, progresses past initialization, and reaches a captured graphics submission. A reproducible blocker is a diagnostic result and leaves that milestone blocked. Record each milestone separately.

## 4. Render B's actual work

| Stage | Work | Proof |
|---|---|---|
| Display and submission | Derive video handles, buffer count, dimensions, pitch, format, queue and flip ownership from guest calls. Audit `src/services/video_*` and `src/runtime/agc_*` for fixed shapes. | The submitted command range belongs to the live allocation. Buffer reuse, labels, waits and flip completion follow actual execution. |
| Capture and reduction | Extend `agc_dynamic_capture.hpp`, `agc_draw_inputs.hpp` and `src/gpu/commands.cpp` only for observed missing packet families. Track indexed draws, compute writes and dependencies as required. | Offline reduction preserves command order and identifies the first unsupported packet or missing range. Failed capture publishes no partial resource set. |
| Shader translation | Start with a cold B cache. Use `tools/anyps5`, the private translation dependencies and `experiments/gpu/realtime_shader_cache.mm`. Capture real shader inputs, stage linkage, descriptors and referenced memory. Validate cache keys against code, ABI, layout, compiler and target. | A cold compile and warm replay of the same submission agree. Unknown variants produce a precise failure or a validated compilation request. |
| Metal and presentation | Check render passes, texture layout, depth, stencil, blending, compute barriers and final display selection. Compare intermediate targets to the selected flip. Keep the existing lighting exception scoped to its exact shader and state. | A captured frame, a completed GPU readback and an on-screen presentation have separate evidence. Verify a recognizable scene and subsequent changes, including normal dark transitions. |

If B depends on an unsupported graphics family, isolate one representative submission for offline work. Do not expand the renderer based only on guesses about the game's genre.

## 5. Get to interactive gameplay

Move the frame 963 fingerprint, fixed Cross timing and benchmark hashes in `experiments/live/progression.mm` and `tools/ssh_bench.py` into A-specific test expectations. A normal session should accept user input from launch. Keep input scripts optional and separate from runtime correctness. A colored pixel alone must never trigger New Game.

Run a neutral control and a scripted run from the same initial state. Verify guest pad polls, an action accepted by the game, a visible state change, and release. Use actions appropriate to B. Compare against idle animation and camera motion. Stop, restart and verify no stale input, shader bindings, handles, saves or framebuffers.

Apply the U7 cold and warm isolation matrix, including failed and cancelled sessions, to both games. Confirm at least one real UI input in each interactive run.

**Acceptance** · Three cold launches reach B's own interactive scene. Each sustains at least 60 seconds of visible controlled play. Complete A → B → A on the same build, then a ten-minute B session with a scene transition. Report median and p95 frame times, stalls and memory growth separately from compatibility. Do not claim real-time performance from a single rendered scene.

## Report for each candidate

Record the tested build, source version, cold or warm cache, earliest unsupported operation, last verified milestone and reproducible regression case. Run the same checks against A after each shared fix. Feed blockers back into the relevant unification milestone. Do not create a separate launcher or title-specific execution path.
