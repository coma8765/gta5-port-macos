# A PS5 compatibility platform for macOS

Build one macOS runtime for multiple PS5 games. ANIMAL WELL is the first private integration fixture. Select behavior by capability and keep title-specific expectations in tests.

**Current milestone** — Two generated guest contexts can call a checked read service and resume through a guest return. Drawing variants of A and B submit synthetic commands, receive completed fences and flip distinct Metal frames. ANIMAL WELL reached its first verified libc call in the [5C Live experiment](STEP5C.md). The [extended 5D run](STEP5D.md) returned from `_init_env` and both `atexit` registrations. The entry stub then called `DT_INIT` and returned after 144 constructors. Main reached the game-intent initialization import. The opt-in offline models initialized game intent and opened a virtual video port. The user service initialized with priority 700. The guest stopped at the unresolved `scePadInit` call.

**Fork progress** — [5A and 5B evidence](STEP5AB.md) covers static provider comparisons and generated serialized startup. The no-provider baseline still blocks. The 5C mode stops at the first import. The two 5D modes stop before callback registration and before the initializer call, respectively.

### Parallel workstreams

Start each branch from the merged [Step 5 baseline](https://github.com/coma8765/gta5-port-macos/pull/13) or a later reviewed revision. See [task ownership and integration checks](PROCESS.md).

| Workstream | First deliverable | Evidence to advance |
| --- | --- | --- |
| [5A · Startup imports](#5a-resolve-startup-imports) | Explain the five unresolved writes and the rejected dependencies | Every required dependency and startup write has a verified provider. Every deferred call has a defined resolution or stop policy |
| [5B · CPU qualification](#5b-qualify-one-cpu-configuration) | Test the exact backend and execution mode intended for startup | Generated guests pass isolation, ABI, initialization, fault, service and cancellation checks |
| [6A · macOS window](#6a-show-a-synthetic-draw-in-a-macos-window) | Present the existing synthetic Metal draw with diagnostics | Changing the input literal visibly changes the frame. Readback and presentation both pass with the CPU disabled |

**First execution** — [5C](#5c-attempt-one-bounded-start) joined 5A and 5B for a bounded stop at the first service boundary. [5D](#5d-implement-services-as-the-guest-reaches-them) adds the observed services one at a time. A window is optional for this work.

**From window to game frame** — [6B](#6b-present-generated-guest-frames) presents generated guest frames independently of private startup. [Step 6 Live](#step-6-live-present-a-frame-from-a-running-game) requires both the renderer and a running game that reaches a graphics submission.

### What the merged code proves

| Baseline | Verified result | Remaining limit |
| --- | --- | --- |
| [Step 2](STEP2.md) and [Step 3](https://github.com/coma8765/gta5-port-macos/pull/10) | The loader reports 17 direct dependencies and all 3,223 main relocations. Generated tests verify typed bindings | Five startup writes are unresolved. The 406 deferred calls have no executable thunks |
| [Step 4](https://github.com/coma8765/gta5-port-macos/pull/11) | Serialized Unicorn passes 100 schedules and 100 cancellations. Raw and mapped A → B → A agree | Synthetic timing varies. No CPU configuration qualifies for private input yet |
| [Step 5](https://github.com/coma8765/gta5-port-macos/pull/13) | Fixture C reads distinct bytes from two handles through both content sources. Release passed 27/27 including four read-only private checks and 12/12 with CPU disabled | Only the harness registers the test ABI. The private startup ABI and services remain unverified |
| [Step 6 offline](https://github.com/coma8765/gta5-port-macos/pull/12) | A decoded literal controls RGB gain in two offscreen Metal draws | C1 inspection is separate. Guest shader pairs, renderer selection and live presentation remain open |

## 1. Starting point and scope

The merged baseline includes five CMake libraries, a read-only CLI, generated guest fixtures and CPU and GPU experiments. Initial measurements used arm64 macOS 26.7.3 with Apple Clang 21, CMake 4.5 and a discoverable Metal compiler.

The [PS5 hardware specifications](https://blog.playstation.com/2020/03/18/unveiling-new-details-of-playstation-5-hardware-technical-specs/) describe an x86-64 CPU and an RDNA 2-based GPU. Plan for three distinct translation problems on this Mac.

| Boundary | Proposed first implementation | Evidence needed |
| --- | --- | --- |
| Guest instructions | An arm64-hosted x86-64 engine and an experimental x86-64 Rosetta worker | Correct integer, floating-point, SIMD, TLS, atomic and fault behavior, then measured throughput |
| Guest operating environment | A process loader and high-level implementations of imported services | Correct calls, returns, memory effects, waits and errors in independent programs |
| Guest graphics | Decode submissions into validated state, resources and shader operations, then compare Metal and MoltenVK | Correct guest-generated frames and synchronization across distinct workloads |

Start with offline applications from the user's own authorized, already readable dumps, decrypted where required. No key acquisition, decryption or protection removal is part of this project. Keep keys, firmware, SDK files, game data, extracted modules and private captures out of Git, CI artifacts and releases. Inspect readable ranges individually. A readable header says nothing about the remaining segments or rights to distribute them.

Defer a complete console OS, firmware boot, network services and a general package manager. Reassess the user-mode approach if a required behavior cannot be represented at this level.

## 2. Platform boundaries

Use C++20, CMake and CTest in one repository. Keep one CLI and a common session lifecycle for the future app. Keep the five internal static libraries independently testable. The CPU target is optional. The generated drawing harness connects the session to the GPU through synchronous submit and flip callbacks.

### Five internal libraries

| CMake target | Owns | Direct platform dependencies | Standalone test |
| --- | --- | --- | --- |
| `ps5_content` | Directory and image readers, metadata, read-only application tree | None | Identical files through two different sources |
| `ps5_loader` | Module formats, dependency graph, mapping and relocation plans | None. Receives a bounded byte reader | Load a memory-backed ELF without an image reader or CPU |
| `ps5_cpu` | Register state, execution backends, faults and service exits | None. Receives a guest memory interface | Execute a tiny program and return a typed exit without linking services |
| `ps5_gpu` | Packet decoder, state, shader translation and render operations | None. Receives bounded snapshots and a renderer interface | Decode an offline submission without a CPU, OS services or window |
| `ps5_runtime` | Session, guest memory ownership, linking policy, threads, services, scheduling and reporting | Content and loader, optional CPU and GPU | Run A → B → A against deterministic backends |

Keep shared value types and narrow interfaces in `include/ps5/`. Each component owns its public header and keeps implementation details private. The four lower-level libraries are independent. The loader returns a mapping plan for the runtime to apply. When guest code requests a service, the CPU returns control to the runtime for dispatch. GPU completion reaches the scheduler through an event. This prevents a CPU → services → CPU dependency cycle.

```text
CLI or macOS app
├── host adapters for display, input and audio
└── ps5_runtime
    ├── ps5_content
    ├── ps5_loader
    ├── ps5_cpu
    └── ps5_gpu
```

Compile Objective-C++ display, input and audio adapters at the app boundary. Link engine-specific dependencies privately. If Rosetta qualifies, put the x86-64 worker in a separate executable and expose an arm64 proxy through `ps5_cpu`. Keep a single build, revision and release. Split out a package only when a second consumer needs independent releases. Add a CTest target per library and check the dependency graph in CI.

- **Input is replaceable.** A directory source and a PFS/PFSC source both expose bounded reads, directory listing and file metadata. A common resolver reads application metadata, chooses the declared or standard entry path and builds an immutable descriptor. Only the source adapter knows about sectors or compression.
- **One session owns all mutable guest state.** Give each session its own address space, handles, event queues, virtual clock, mount table, service instances and GPU resources. Use versioned, validated keys for shared immutable caches. Keep saves under a writable user and title namespace separate from content.
- **Select behavior by capability.** Resolve modules and symbols by guest identity, version and ABI. Choose decoders by validated format and feature flags. A title ID may identify a library entry, report or save namespace. Never use it to select code paths, patches, shaders or service return values.
- **Keep guest and host separate.** Guest addresses are integers checked by the memory subsystem. Resolve guest paths through explicit virtual mounts. Route calls through typed handlers. Never pass guest pointers, system calls or arbitrary paths directly to macOS.
- **Make failures reproducible.** Each stage reports a stable reason code, last successful stage and relevant context such as a file offset, guest PC, module and symbol, or GPU operation. Keep traces bounded. Do not include raw game files, memory dumps or save contents in routine reports.

### Available commands

After the [Release build](../../../README.md), use a local image or application directory as `SOURCE`.

```sh
build/ps5run inspect "$SOURCE" --json
build/ps5run check "$SOURCE" --json
```

`inspect` reads metadata. `check` produces a static plan. A zero exit means the report completed. Inspect `status`, `executed` and `blockers` to determine what happened. Keep private reports local.

Steps 5A, 5B and 6A keep private input read-only. Step 5C introduces a separate opt-in execution experiment after qualification. Offer an instruction limit only where counting is exact.

## 3. Implementation sequence

### Step 1 — Test the highest risks in parallel

Retain the following protocol for reproducing the Step 1 experiments and comparing future backends. The CPU and graphics experiments run independently of the private image.

#### 1A. Generate two independent guest programs

1. In `tools/fixtures/`, pin [Clang](https://clang.llvm.org/docs/CrossCompilation.html), [LLD](https://lld.llvm.org/) and [llvm-readobj](https://llvm.org/docs/CommandGuide/llvm-readobj.html). On this machine `xcrun` found the compiler and `llvm-objdump` but could not locate `ld.lld` or `llvm-readobj`. Include them in the test toolchain. Cross-assemble original freestanding x86-64 routines, avoiding macOS startup code and SDK dependencies.
2. Use the same routines as raw CPU tests and as ELF payloads. Let LLD handle standard ELF layout. Write a small deterministic test packer only for the extra wrapper records, import identifiers (NIDs), metadata and deliberate corruptions. Keep known test identifiers in a manifest. Validate any real identifier encoding separately against independent, permitted examples.
3. A tests a plain ELF, integer result and one service exit. B varies load address, wrapper placement and dependencies, then exercises TLS, relocation and an error return. Store expected state and call order independently of the loader. Regenerate twice, compare hashes and cross-check the ELF with a separate reader. A simulated ABI test proves only the behaviors it covers.

#### 1B. Compare CPU paths on this Mac

**Measured baseline.** On macOS 26.7.3 the native process reported 16 KiB pages and an x86-64 process reported 4 KiB. A translated system utility reported `sysctl.proc_translated=1`. The AVX and AVX2 feature queries returned zero, as did the corresponding CPUID bits in a temporary Intel Mach-O test. Nevertheless, 256-bit `vaddps` and `vpaddd` each produced the expected eight results. Disassembly confirmed both instructions. These two examples do not establish general SIMD coverage. See the [Step 2 results](STEP2.md) for later TLS and scheduling tests with Unicorn. Game speed remains unmeasured.

1. In `experiments/cpu/`, compare [Unicorn](https://www.unicorn-engine.org/docs/beyond_qemu) on arm64 with a separate x86-64 Mach-O worker under [Rosetta](https://developer.apple.com/documentation/apple-silicon/about-the-rosetta-translation-environment). Rosetta translates the Intel process. The worker must still load the guest, handle its ABI and mediate services. [Apple limits general Rosetta support to macOS 27 and earlier](https://developer.apple.com/news/?id=w5ngl9k2). Keep an arm64-hosted path even if the worker wins.
2. Test both linked routines and loader-mapped original code under the intended [signing and JIT configuration](https://developer.apple.com/documentation/apple-silicon/porting-just-in-time-compilers-to-apple-silicon). Reserve representative guest ranges without replacing host mappings. Check two threads with distinct `FS`-relative TLS, host callback round trips, atomics, memory ordering, SIMD state, stack alignment, faults, and interruption of a tight loop. Measure service and interprocess communication costs. Do not infer instruction support from the CPU family alone.
3. Keep the worker restricted to synthetic routines until there is a tested mechanism for memory isolation, host-call mediation and cancellation. A separate process alone cannot enforce the guest ABI. Reject a backend for real input if unmediated host calls or access outside guest memory remain possible.

**Proposed decision rules.** Freeze the workload, thresholds and machine configuration before collecting results. These engineering targets compare candidates. Actual game workloads require a second measurement.

| Test | Continue | Switch or stop |
| --- | --- | --- |
| Correctness and control | All expected registers, memory, traps and service results match. 20/20 cold launches succeed and 100/100 cancellations finish within 100 ms each | Any failure blocks real-input use of that candidate. Record the failing fixture and keep a correct diagnostic path |
| Fixed synthetic tick | Use 100,000 seeded integer/branch iterations, 16,384 vector operations, 1 MiB of memory traffic and 64 service round trips. At a provisional 60 Hz, worst-run p95 CPU plus service time ≤10 ms | Above 10 ms through 16.67 ms, profile once and retest or prefer a passing engine. Above 16.67 ms, drop that candidate from the provisional real-time path |
| Actual workload | Derive period T from the guest’s requested display cadence or an independent reference. Target p95 CPU plus services ≤0.6T and at least 99% of frames ready by their presentation deadlines | If neither candidate qualifies, pause real-time claims, profile the bottleneck and test another backend against the same fixtures before funding a custom translator |

Use release builds with the same guest bytes and required checks enabled. Verify final checksums. Warm up for 100 ticks, then run three batches of 1,000 ticks per candidate. Record p50, p95, cold start, peak memory and build versions. Report unsupported workload variants separately. A fast linked Mac routine cannot qualify a guest execution path.

#### 1C. Decode one independent graphics submission offline

1. Use the public PS5_Vulkan [C1 driver submission](https://github.com/mihawk-99/PS5_Vulkan/blob/3a6f00df0c1cc35c6514290b6c4949769fce0b6a/golden/c1-triangle/c1-triangle-1.json) together with its [run metadata and stage snapshots](https://github.com/mihawk-99/PS5_Vulkan/blob/3a6f00df0c1cc35c6514290b6c4949769fce0b6a/golden/c1-triangle/run-1.json). Record the pinned revision, provenance, licenses and digests locally. Keep third-party captures optional. Use original miniature records for the default CI tests.
2. In `experiments/gpu/`, independently parse the captured 104 words as 18 Type-3 packets. Verify draw headers at zero-based word offsets 58 and 85 with counts 6 and 3, and release operations at 88 and 96. These are structural checks verified during planning. Resolve the table referenced at word 37 using the matching stage snapshot, then omit that mapping and expect a precise missing-range failure. Reject truncation and never fill missing capture data with invented values.
3. Compare one decoded register change and one shader operation with independent evidence. Use [AMD’s ISA resources](https://gpuopen.com/machine-readable-isa/) for the relevant architecture only. Validate PS5-specific descriptors and command semantics separately. List unresolved fields and the next evidence needed.

**Pass when** the decoder accounts for the packet boundaries, demonstrates the state lookup and rejects both negative cases. Track shader semantics separately. This public driver sample tests a real command stream. A commercial game's AGC calls, complete resource state and pixels remain unverified until step 6.

#### 1D. Attempt minimal startup alongside content work

Reproduce startup with fixture A and inspect the private entry and its dependency graph separately. Use Step 5C for the bounded live attempt after the Step 4 eligibility checks and Steps 5A and 5B pass. A CPU isolation failure blocks the live attempt only.

**Milestone review** — [Step 1](https://github.com/coma8765/gta5-port-macos/pull/2) ruled out both original configurations for live use. Step 2 established a separate serialized diagnostic mode. Retain the original failures and track each mode independently.

### Step 2 — Open multiple content sources without modifying them

**Completed for the [documented subset](../../../README.md).** Preserve the read-only directory and image implementations, bounded [zlib](https://zlib.net/manual.html) decompression, eight-block cache, nested traversal and active allocation bitmap validation. Continue testing checksums, contiguous and FAT-linked streams, UTF-16 names, traversal, truncation, overlapping allocations and cross-block reads.

**Follow-up** — Add a missing up-case table fixture alongside the duplicate-table test. Distinguish structural validation of the [exFAT system entries](https://learn.microsoft.com/en-us/windows/win32/fileio/exfat-specification#72-up-case-table-directory-entry) from full Unicode case matching.

**Regression check** — Content descriptors, file hashes and process plans must match across both sources. Keep the optional private image hash unchanged.

### Step 3 — Build a loader and dependency inventory

**Merged baseline.** Preserve these loader guarantees when resolving startup imports in Step 5A.

1. Preserve the existing ELF and wrapper readers, physical segment backing, mapping checks, TLS plans and dependency order. Keep unsupported or opaque candidates unbound. Treat constructor order as a plan until initialization is tested.
2. Use the typed runtime service interface in `include/ps5/loader.hpp` with descriptors carrying the required and offered module, symbol identifier, ABI, version and function or data kind where known. Keep host callbacks out of the loader. Return a guest binding or a precise reason. Preserve ordinary unversioned ELF lookup for the existing synthetic cases.
3. In `src/loader/linker.cpp`, test two providers with the same identifier. Vary one qualifier at a time. Reject ambiguous or incompatible candidates and never satisfy a call with a data export. Keep weak, strong and deferred cases distinct.
4. Keep the negative-addend regression. For an absent weak symbol and `R_X86_64_64` with addend −3, test the full-width value `0xfffffffffffffffd`. Keep target-address bounds and permission checks separate from arithmetic on the stored value.
5. Keep `ps5run check` able to explain each required startup write and deferred call. Retain the target, addend and decision for each write, even if the provider lookup is shared. Keep rejected candidates outside the selected graph.

**Pass when** the generated positive and negative binding cases are deterministic, every planned write lands at the expected address in test memory, and the private report accounts for every record in the appendix. A dependency remains unresolved when the evidence is insufficient.

### Step 4 — Integrate the selected CPU path and session lifecycle

**Baseline** — One Unicorn engine serializes two guest contexts with shared memory, separate stacks, registers and TLS. Preserve the 100-seed regression with 200,000 increments per seed, payload 12,345 and distinct TLS results. Keep the Step 1B launch, timing, permission and cancellation controls. Reject negative or non-finite timing samples before assigning a performance result.

1. Separate privileged loader initialization from service access to guest memory. Give a service only bounded operations that check guest permissions on every page. Test zero length, address overflow, crossing a page boundary and a writable first page followed by an unmapped or read-only page.
2. Verify that rejected copies leave destination bytes and file position unchanged. Deny unknown service exits and direct system calls. Check trap identity and resume PC before dispatch. Test cancellation after both guest contexts make progress.
3. Keep the common dispatch loop in the runtime, with scheduling policy independent of the CPU adapter. Keep fixture-specific addresses and assertions in the test harness. Preserve independent raw and loader-backed executions.

**Live eligibility** — Independently verify isolation, system-call and service mediation, fault handling, cancellation, guest startup ABI, initialization and every required binding. A deferred call must either reach a validated target or stop deterministically before use. Keep `backend_unqualified` until these checks are satisfied. Stop with an explicit reason if a workload requires unsupported parallel behavior.

### Step 5 — Implement the guest process and platform services

**Merged synthetic milestone.** [Fixture C](../../../tools/fixtures/C.S) calls `fixture_read` through a typed `GLOB_DAT` binding. The test stub returns to guest code, which checks the result, stack and destination bytes. Keep the two distinct payloads, short read, EOF, invalid handle, rejected copy with unchanged cursor, unregistered trap, cancellation and clean restart as regressions. Run the same handler on directory and nested image inputs.

#### 5A. Resolve startup imports

1. Extend `src/loader/` and `src/runtime/preflight.cpp` using the existing typed plan. For each startup write, retain the importing module, symbol index, relocation type, target and addend. Record the provider, identifier, ABI, version and function or data kind with evidence for each known field. Explain missing or conflicting evidence.
2. For the [first private fixture](#appendix--first-private-compatibility-fixture), account for 2,812 relative writes, five unresolved writes across four names and 406 deferred calls. Preserve both type-1 targets for the shared name. For all 17 direct dependencies, identify required exports, TLS requirements and initializer entry points. Record unknowns explicitly. Module order alone cannot establish which initializers must run.
3. Bind each required write to a verified guest export or typed runtime provider. Check permissions, target bounds and resulting bytes in generated cases. Reject ambiguous, untyped or incompatible private bindings. Preserve ordinary unversioned ELF lookup. A provider for one symbol cannot satisfy an entire dependency. Keep unsupported wrappers opaque.
4. Classify deferred calls separately. Each must resolve to a validated function or stop before use, with the importing module and target identity available for diagnostics. The 406 entries do not require 406 implementations before the first start. An eager relocation cannot use this exception.

**Review evidence** — Preserve the no-provider baseline in `tests/integration/preflight.py`. Compare it with a separate plan using explicit providers and explain each changed decision. Both runs must preserve the source digest and report `executed: false`.

**Ready for 5C execution** — The plan satisfies all required dependencies and eager writes and identifies every required initializer. Diagnostic improvements can merge while a binding is missing. Report the first blocker and keep execution disabled until it is resolved.

#### 5B. Qualify one CPU configuration

1. Record the backend, execution mode, build and host configuration. Use generated guests to verify mapping permissions, isolation from host memory, checked service copies, direct syscall rejection, trap identity, resume PC, precise faults and teardown. Refuse workloads that require unsupported parallel execution.
2. Use the same startup description as 5A with generated modules. Apply mappings, relocations and TLS in the runtime. Verify the initial stack, arguments, register state, initializer calls and first transfer of control against independent expectations. Record which ABI assumptions still need evidence for the private entry.
3. Repeat the Step 1B controls and Step 4 scheduling tests. Require 20/20 cold launches, 100/100 cancellations within 100 ms each and all 100 seeded schedules with correct memory and TLS. Report worst batch p95 separately for single and paired runs. Apply the 10 ms and 16.67 ms thresholds to real-time suitability.

**Pass** — All correctness and control checks pass for the named configuration. Preserve failures and skipped prerequisites. A timing result cannot waive an isolation failure. Keep `backend_unqualified` until the joint eligibility checks below also pass.

#### 5C. Attempt one bounded start

1. Integrate 5A and 5B on one revision. Build the shared startup path and test it with generated guests while private execution remains disabled. Exercise a resolved deferred call and an unresolved call that stops before use. Verify the reported target, guest PC and absence of side effects.
2. Before a private run, require both workstreams to pass. Recheck the entry mappings, startup ABI, permissions, TLS, initialization requirements, all eager bindings and the handling of each deferred call. Any missing prerequisite leaves the run blocked with `executed: false`.
3. Use a separate opt-in local runner with a fresh session, a five-second deadline, a finite dispatch limit and cancellation. Keep `inspect` and `check` read-only. Stop at a verified call target before running the handler, or earlier on an unsupported operation, fault or exhausted budget. Never invent a return value.
4. Record whether guest instructions ran, the last observed stage, module, guest PC, target identity if available, stop reason, elapsed time and dispatch count. Check teardown and the unchanged source digest. Keep private reports local.

**Pass** — A bounded run reaches a verified guest service boundary with the expected target and resume PC. The handler can still be unimplemented. For an earlier stop, report the highest stage actually observed and route the blocker to the responsible component.

#### 5D. Implement services as the guest reaches them

Use the [parallel service plan](../parallel-platform-services/PLAN.md) to inventory imports, assign stub policies and develop service families concurrently. Activate each reviewed handler at its observed guest boundary.

1. Reproduce the first identified service boundary from 5C in an original fixture. Establish its ABI, errors, memory effects and return behavior independently. Use [shadPS4 kernel behavior](https://github.com/shadps4-emu/shadPS4/tree/main/src/core/libraries/kernel) only as a hypothesis. Verify PS5 layouts and semantics separately.
2. Extend the session-owned registry in `src/runtime/session.*` and typed handlers in `src/services/`. Use checked guest memory and virtual resources. Add memory, clock, threading or event services as observed. Reject unknown calls before side effects.
3. Test success and error returns in guest code, unchanged state on failure, cancellation and restart. Rerun A/B/C and the bounded start. Keep each service independently reviewable.

**Pass per service** — The validated guest call returns to its caller with the expected state. Record the next boundary or blocker. Repeat until the guest reaches a graphics submission, then pass the evidence to Step 6 Live.

### Step 6 — Translate guest graphics and validate the first live frame

**Merged offline milestone.** The [synthetic fragment test](../../../experiments/gpu/README.md#synthetic-fragment-test) interprets one decoded `V_MOV_B32` literal as an RGB multiplier in a fixed Metal shader. Keep the independent C1 inspection and headless pixel tests. The [offscreen backend comparison](../../../experiments/gpu/compare/README.md) keeps direct Metal for the synthetic workload. Both routes passed the pixel and fence checks. Live submissions remain unverified.

#### 6A. Show a synthetic draw in a macOS window

1. Add an opt-in Objective-C++ window in `src/macos/` using AppKit and MetalKit. Share the draw code with `experiments/gpu/offscreen.mm`. Scale the existing 32×32 RGBA8 target into the window. Keep platform UI out of `ps5_gpu`. The demo must work with `PS5_CPU=OFF` and no private files.
2. Label the source **Synthetic**. Show the gain, frame ID, drawable size, last completed fence, presented frame count and last error. Keep diagnostics outside the render target. Show guest execution, CPU and memory statistics only when connected to a real session.
3. Toggle the literal from 1.0 to 0.5 and back without changing the shader. Verify the top-left RGB changes from (120, 40, 60) to (65, 30, 45) and back. Preserve the offscreen checks for 1,024 exact clear pixels, 496 interior pixels within one level per channel, exact exterior pixels and fence order.
4. Observe drawable presentation separately from command completion. Exercise resize, minimize and restore, close and reopen. Reject an invalid shader with its word offset and keep the last good frame. Do not count a rejected submission as presented.

**Pass** — On a Mac with a display, verify a visible frame for each gain and record the presented frame IDs. Keep headless CTest independent. A missing display or device is a reported skip and leaves presentation unverified.

#### 6B. Present generated guest frames

**First guest-submitted frame** — [Generated drawing variants of A and B](../../../experiments/gpu/README.md#generated-guest-frames) submit their own commands, shader literals and textures. The session checks guest ranges, snapshots the bytes for `ps5_gpu` and returns the completed fence before accepting a flip. The opt-in AppKit window presents the verified Metal readbacks. This experiment covers one synchronous submission per session.

**Synthetic renderer coverage** — The [shader pair and queue tests](../../../experiments/gpu/README.md#synthetic-shader-pair-and-queue) cover split register updates, translated vertex data, fragment sampling, texture versions and separate completion, flip and presentation records. A and B still submit once per session. [Generated guest M](../../../experiments/gpu/README.md#multiple-frames-in-one-synthetic-session) submits three frames in one session, changes RGB operations and reuses Metal resources across completed draws. [Synthetic capture and offline replay](../../../experiments/gpu/README.md#generated-submission-capture-and-offline-replay) record queue metadata, resource snapshots and fence events for A, B and M. Replay can run with CPU support disabled. Capture, replay and presentation from a running game remain unverified.

**Renderer work** — Extend coverage in separate changes while preserving the generated frame tests.

1. **Decode commands.** Extend the verified packet reader in `src/gpu/commands.cpp`. Distinguish AGC library calls, command packets and display flips. Track queue order, register changes, indirect reads, address bounds, resource versions, tiling, formats and fences. Stop on unsupported operations with a packet offset. Use hand-built positive and negative cases for known fields and compare against independent recorded observations.
2. **Translate a shader.** Use `src/gpu/shader/` to decode one small vertex and fragment pair into typed operations. Check instruction lengths, operand values, lane masks, interpolation and resource bindings independently. Compare the supported subset with the [AMD ISA decoder](https://github.com/GPUOpen-Tools/isa_spec_manager) where architectures agree. Reject unsupported operations. Check a known shader result before testing rasterization.
3. **Choose the host backend.** In `experiments/gpu/`, run one offscreen clear and textured, blended triangle through the same decoded state. Compare direct [Metal](https://developer.apple.com/documentation/metal/) with validated [SPIR-V](https://github.com/KhronosGroup/SPIRV-Tools) and Vulkan via [MoltenVK](https://github.com/KhronosGroup/MoltenVK). SPIR-V can also feed [SPIRV-Cross](https://github.com/KhronosGroup/SPIRV-Cross) for Metal shaders. Both designs still need a guest decoder and shader translator.
4. **Make the comparison decisive.** Require exact clear colors, agreed interior samples within one 8-bit level per channel, correct fence order and no missing features for the test. Compare cold compilation, warm p95 over 1,000 draws, memory and implementation effort. Choose one passing route. Prefer the smaller implementation if warm timings are within 10% and both meet the frame budget. If neither passes, isolate the first failing stage before adding features.
5. **Integrate one renderer.** Reuse the 6A window. Cache pipelines by shader, state, translator version and device capabilities. Test buffer reuse, synchronization and teardown. Keep the original A and B startup regressions alongside the drawing variants.

**Pass** — Both generated guests submit different frames, match independent readbacks and reach presentation. A missing resource or unsupported command stops with a precise offset before presenting a new frame.

#### Step 6 Live. Present a frame from a running game

**Generated video output** — [Guest V](../../../experiments/gpu/README.md#generated-video-output) opens the Step 5D virtual port, registers two 32×32 RGBA8 buffers and flips three guest-written frames through the shared Metal viewport. Tests distinguish headless completion from confirmed presentation. Registration and flips use a synthetic protocol. The game has yet to reach those calls.

**[6 Live UI](../../../README.md#step-6-live-ui)** — The persistent macOS app runs inspection and bounded startup through the CLI workers. It shares a Metal viewport with the generated frame experiment. Sample presentations and startup reports are separate. The game frame milestone remains open.

**[Graphics submission bridge](../../../experiments/gpu/README.md#graphics-submission-bridge)** — The bounded runtime can snapshot a registered submission site and pass it to `ps5_gpu`. Generated tests exercise capture before decode, failure diagnostics and offline replay. The current live prefix initializes the user service and stops at `scePadInit`. No submission site has been verified there.

Once 5D reaches a graphics submission, record the queue, guest PC, buffer ranges, resource snapshots and synchronization order privately. Replay the submission offscreen and isolate the first missing or divergent state. With 6B verified, trace a fresh live draw through buffer registration, display flip and presentation.

**Pass** — Correlate a running game's own submission with the frame displayed in the window. Report capture, replay and live presentation separately. A synthetic draw or prerecorded replay earns no live-frame credit.

### Step 7 — Add interaction, audio and persistent state

1. In `src/services/{pad,audio,save,user}.cpp`, define controller polling, audio buffers, user identity, storage limits, errors and save transactions. Connect `src/macos/{input,audio}.mm` to keyboard, controllers and host audio output. Add mixing or additional audio processing when a guest requires it.
2. Test controller disconnects, input edges, focus loss, buffer timing, silence, underruns, pause and resume. Drive the test clock and record frame times and audio drift. Keep host callbacks independent of guest memory lifetime.
3. Use atomic save replacement and recovery tests. Exercise two users, two titles, interrupted writes and cold restarts. Leave the source read-only. Verify a failed launch cannot contaminate the next session.

**Pass when** scripted input changes guest state and output, audio plays without an accumulating timing error, and only the intended user and title can reload the save. Repeat A → B → A with rendering, input, caches and persistent state enabled.

### Step 8 — Ship a reusable macOS launcher and compatibility report

1. Reuse the Step 6 presenter in a thin app under `apps/macos/` that registers local sources, displays title, version and last result, and lets users launch, pause, resume, stop and reopen a session. Use the CLI’s runtime and report schema. Handle missing files and updates without discarding saves.
2. In `tests/integration/`, run headless synthetic tests on every change. Add opt-in tests for user-supplied images by path. Separate local evidence from publishable test fixtures. Review signing, entitlements and the selected CPU backend on a clean Mac before packaging.
3. For each title and version, record the highest **observed** milestone and its evidence. Track identified, mapped, executing, first frame, interactive, and save/relaunch separately. Record unsupported services and graphics features even after a successful boot.
4. Measure startup time, median and p95 frame duration, peak memory and audio underruns for a repeatable scene. Compare against the title’s observed target cadence. Profile the limiting subsystem before optimizing it.

**Proposed compatibility check** — Run the first local title through three cold starts, a ten-minute interactive session, an area change and a save/relaunch where available. Repeat with an independently supplied second title using the same build and launch path. Until then, report the first title’s results and mark multi-game compatibility unverified. Restrict compatibility claims to the scenes and behaviors tested.

### Adding the next game

Run `inspect` and `check` on the new source. Compare its required modules, relocations and service versions with the supported capabilities. When eligible, run a bounded session and record the first missing behavior. Reproduce that behavior in a small original fixture, extend the relevant shared component, and rerun all previous fixtures and local titles. A game whose requirements are already met should need only a library entry and a test result, with no new source files.

## 4. Effort and uncertainty

These are the original planning ranges for one experienced developer per workstream, with overlap across workstreams. They assume a usable existing CPU engine. That assumption remains unproven. Re-estimate execution work after 5B qualification and the first 5C run. A custom translator, broad compatibility and full game completion are outside these ranges.

| Work | Person-weeks | Main uncertainty |
| --- | --- | --- |
| CPU integration and initial services | 6–16+ | Thread semantics, TLS, correctness, performance and missing imports |
| Graphics through one live frame | 12–40+ | Packet semantics, shader variants, resource formats and synchronization |
| Initial interaction, audio, saves and launcher | 4–10+ | Timing, host integration and regressions across sessions |

No calendar delivery date follows from these ranges. Revisit the largest unknowns after the first live service boundary and the first live submission.

## Appendix — First private compatibility fixture

All observations below come from read-only inspection of a local file. Keep these values in an opt-in integration test. Derive all runtime decisions from parsed inputs. The game has not been launched.

To check a matching local image, run the following commands from the repository root.

```sh
export SOURCE='assets/raw/ffpfsc/ANIMAL WELL 01.000.011 PPSA22520.ffpfsc'
stat -f '%z' "$SOURCE"
shasum -a 256 "$SOURCE"
hexdump -C -s 0x60000 -n 48 "$SOURCE"
```

| Check | Expected result for this file |
| --- | --- |
| Source length and SHA-256 | 109,838,336 bytes · `17d74b91f326a9e84ceb98f1d71020940da658ae3e545663508fb701498cfce3` |
| Outer layout | PFS → `PPSA22520.exfat` → PFSC at file offset `0x60000`. The stored stream is 109,402,408 bytes |
| PFSC index | 2,900 offsets describing 2,899 blocks of 65,536 bytes. 1,440 are stored directly and 1,459 inflate cleanly with zlib |
| Logical lengths | 189,988,864 bytes including block padding. exFAT exposes 189,935,616 bytes. Both boot region checksums match |
| exFAT SHA-256 excluding padding | `46834618c649cab720ea190e0a06dc7a6b9426b6e910ad38f8c0183f21bd7802` |
| File tree | 26 files and six directories below root. `sce_sys/param.json` identifies ANIMAL WELL, `PPSA22520`, version `01.000.011` |
| Exact entry file | `/eboot.bin`, 36,264,122 bytes · `f47f00463f9b3b3e5e0b5e8ccd0318fc944e2eb649009fa4530a351aa5beb0d4` |
| Executable metadata | Wrapper with 12 records. Little-endian x86-64 ELF64 header at `+0x1a0`, type `0xfe10`, entry value `0x70`, 14 program headers and five `PT_LOAD` segments |
| Loader regression | All five loadable ranges match the corresponding bytes of the separate ELF backup in this image. Their physical offsets differ. Select the canonical entry and validate mappings from its records |
| Linker baseline | 17 direct `DT_NEEDED` entries. Main executable relocation counts by numeric type are 2 × type 1, 3 × type 6, 406 × type 7 and 2,812 × type 8 |

**Verified private baseline** — Of 17 direct dependencies, 14 had no candidate in the searched paths, two had unsupported wrappers and one had an unsupported library type. The first blocker was `eboot.bin:unsupported_wrapper:fakelib/libSceAgcDriver.sprx`. Three dependencies of the rejected libc candidate stay outside the selected graph.

**Step 5A baseline** — Preserve all 3,223 main relocation records. The 2,812 relative writes are planned. The five unresolved startup writes reference four distinct symbol names. Both type-1 writes share one name. For each required write, record what is known about the provider, ABI, version and symbol kind, plus the evidence still needed. Distinct names alone do not establish binding identity. Track the 406 deferred calls separately. Do not infer availability from a similar filename or manufacture successful bindings.

The dependencies include kernel and C runtime services, AGC graphics, video output, NGS2 and audio output, input, save data, user and system services. Treat these names as inventory. Determine the necessary behavior from the actual calls. The image also contains `fakelib/`, `sce_module/`, `ampr_emu.index` and backup files. Their presence does not prove that the application can boot or that every dependency is available.
