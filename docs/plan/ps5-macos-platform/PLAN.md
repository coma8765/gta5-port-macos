# A PS5 compatibility platform for macOS

**Status** — Step 1 merged in [PR #2, reviewed at `ddd4a51`](https://github.com/coma8765/gta5-port-macos/pull/2/commits/ddd4a5180afc1ebe9db0667f2d3385093f482cba2ae4f89cbb480b56bc89e4f3). The next batch is proposed for review. See [delivery and ownership](PROCESS.md).

Build one macOS application that can inspect, launch and report compatibility for different PS5 games. Start with a user-mode runtime on Apple silicon. Run the guest program, implement the PS5 services it calls, and translate its graphics and audio work to macOS. Use ANIMAL WELL as the first real test of that path. A second program must exercise the same runtime from the beginning.

**Next milestone** — Produce a validated guest process layout for the synthetic programs and a complete account of what prevents the first real application from starting. Keep the private image read-only. Its first live service call is a later milestone that requires a qualified CPU backend.

### What Step 1 established

The clean Release build passed all 11 CTest checks, including the private inventory regression. The full CPU comparison runs separately. Both candidates failed correctness or isolation checks despite meeting the synthetic timing target.

| Evidence | Decision |
| --- | --- |
| Synthetic A → B → A reached service exits. B resolved its library export and the caller observed −22 | Preserve this regression and add independent execution of the raw routines |
| Concurrent Unicorn engines lost locked increments in shared memory | Keep the parallel configuration disqualified. Test serialized scheduling separately |
| Rosetta failed the TLS and code placement probes and lacks guest isolation | Keep it as a synthetic comparison only |
| The C1 decoder parsed 18 packets and rejected missing state and truncation | Continue offline rendering work. A live game submission remains unobserved |
| The image inspector found five loadable segments and 17 direct dependencies using root-only lookup | Extend discovery into subdirectories before classifying dependencies as absent |

### Next batch and exit criteria

Run four independent workstreams against the same reviewed code. They advance the existing roadmap. The integration owner combines the results in `ps5_runtime`.

| Workstream | Deliverable for this batch | Evidence required |
| --- | --- | --- |
| `ps5_content` · Step 2 | Nested read-only application tree | Directory and image sources return identical metadata and file hashes for A and B. Distinguish unsupported paths from absent files |
| `ps5_loader` · Step 3 | Per-module mappings, imports, exports, relocations, TLS and initialization order | Apply both synthetic layouts in test memory. Inventory every dependency and relocation in the appendix, with the module, symbol or operation for each startup blocker |
| `ps5_cpu` · Step 4 | One Unicorn engine with independently saved guest thread contexts | Pass the serialized scheduling checks in Step 4 and report parallel execution separately |
| `ps5_gpu` · Step 6 offline work | Reusable command decoder and one offscreen rendering test | Reproduce the C1 checks and compare an original clear and textured triangle against expected pixels. Report which stages still use synthetic inputs |

**Integration check** — From a clean build, reproduce A → B → A through the shared loader and session. For the private image, emit a read-only preflight report with the proposed layout, binding decisions and unresolved work. Mark the title blocked if any required startup binding, mapping or CPU qualification is missing. Offline graphics can progress independently of startup.

## 1. Starting point and scope

The reviewed baseline includes CMake, CTest, `ps5_startup`, content and loader libraries, and standalone CPU and GPU experiments. Initial measurements used arm64 macOS 26.7.3 with Apple Clang 21, CMake 4.5 and a discoverable Metal compiler.

The [PS5 hardware specifications](https://blog.playstation.com/2020/03/18/unveiling-new-details-of-playstation-5-hardware-technical-specs/) describe an x86-64 CPU and an RDNA 2-based GPU. Plan for three distinct translation problems on this Mac.

| Boundary | Proposed first implementation | Evidence needed |
| --- | --- | --- |
| Guest instructions | An arm64-hosted x86-64 engine and an experimental x86-64 Rosetta worker | Correct integer, floating-point, SIMD, TLS, atomic and fault behavior, then measured throughput |
| Guest operating environment | A process loader and high-level implementations of imported services | Correct calls, returns, memory effects, waits and errors in independent programs |
| Guest graphics | Decode submissions into validated state, resources and shader operations, then compare Metal and MoltenVK | Correct guest-generated frames and synchronization across distinct workloads |

Start with offline applications from the user's own authorized, already readable dumps, decrypted where required. No key acquisition, decryption or protection removal is part of this project. Keep keys, firmware, SDK files, game data, extracted modules and private captures out of Git, CI artifacts and releases. Inspect readable ranges individually. A readable header says nothing about the remaining segments or rights to distribute them.

Defer a complete console OS, firmware boot, network services and a general package manager. Reassess the user-mode approach if a required behavior cannot be represented at this level.

## 2. Platform boundaries

Use C++20, CMake and CTest in one repository. Keep one CLI and a common session lifecycle for the future app. Create internal static library targets as their first tested implementations appear. Keep the experiments standalone until a backend earns a place in the runtime.

### Five internal libraries

| CMake target | Owns | Direct platform dependencies | Standalone test |
| --- | --- | --- | --- |
| `ps5_content` | Directory and image readers, metadata, read-only application tree | None | Identical files through two different sources |
| `ps5_loader` | Module formats, dependency graph, mapping and relocation plans | None. Receives a bounded byte reader | Load a memory-backed ELF without an image reader or CPU |
| `ps5_cpu` | Register state, execution backends, faults and service exits | None. Receives a guest memory interface | Execute a tiny program and return a typed exit without linking services |
| `ps5_gpu` | Packet decoder, state, shader translation and render operations | None. Receives bounded snapshots and a renderer interface | Decode an offline submission without a CPU, OS services or window |
| `ps5_runtime` | Session, guest memory ownership, linking policy, threads, services, scheduling and reporting | The four libraries above | Run A → B → A against deterministic backends |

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

### Proposed command contract

These commands describe the future interface. They are not installed today.

```sh
ps5run inspect "$SOURCE" --json
ps5run check "$SOURCE" --json
ps5run run "$SOURCE" --headless --timeout-ms 5000 --report "$RUN/report.json"
ps5run run "$SOURCE" --user local
```

`inspect` reads metadata. `check` validates modules and estimates support without executing guest code. `run` creates a fresh session. Include the source fingerprint, application version, runner revision, backends, capabilities, milestones and first blocker in a versioned report. Every backend must support a wall-clock deadline. Offer `--max-steps` only with exact instruction counting and reject it explicitly elsewhere.

## 3. Implementation sequence

### Step 1 — Test the highest risks in parallel

Retain the following protocol for reproducing the Step 1 experiments and comparing future backends. The CPU and graphics experiments run independently of the private image.

#### 1A. Generate two independent guest programs

1. In `tools/fixtures/`, pin [Clang](https://clang.llvm.org/docs/CrossCompilation.html), [LLD](https://lld.llvm.org/) and [llvm-readobj](https://llvm.org/docs/CommandGuide/llvm-readobj.html). On this machine `xcrun` found the compiler and `llvm-objdump` but could not locate `ld.lld` or `llvm-readobj`. Include them in the test toolchain. Cross-assemble original freestanding x86-64 routines, avoiding macOS startup code and SDK dependencies.
2. Use the same routines as raw CPU tests and as ELF payloads. Let LLD handle standard ELF layout. Write a small deterministic test packer only for the extra wrapper records, import identifiers (NIDs), metadata and deliberate corruptions. Keep known test identifiers in a manifest. Validate any real identifier encoding separately against independent, permitted examples.
3. A tests a plain ELF, integer result and one service exit. B varies load address, wrapper placement and dependencies, then exercises TLS, relocation and an error return. Store expected state and call order independently of the loader. Regenerate twice, compare hashes and cross-check the ELF with a separate reader. A simulated ABI test proves only the behaviors it covers.

#### 1B. Compare CPU paths on this Mac

**Measured baseline.** On macOS 26.7.3 the native process reported 16 KiB pages and an x86-64 process reported 4 KiB. A translated system utility reported `sysctl.proc_translated=1`. The AVX and AVX2 feature queries returned zero, as did the corresponding CPUID bits in a temporary Intel Mach-O test. Nevertheless, 256-bit `vaddps` and `vpaddd` each produced the expected eight results. Disassembly confirmed both instructions. This establishes two examples only. Guest feature detection, generated code, TLS and game speed remain untested.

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

Implement the smallest reusable parts of steps 2 and 3 needed to read the canonical entry, inspect its dependency graph and initialize a guest stack. Begin with fixture A. With a qualified backend, attempt the local entry under a five-second deadline and stop at the first service boundary, unsupported relocation, missing startup dependency or fault. Record the exact reason without inventing successful service returns. A CPU isolation failure blocks the live attempt only.

**Milestone review** — Record observed failures separately from tests that could not run. Both original CPU configurations failed. The next experiment changes how guest threads share one engine. If this cannot preserve the required behavior, evaluate another backend with the same fixtures. Defer the launcher until both startup and graphics have viable paths.

### Step 2 — Open multiple content sources without modifying them

1. Extend `src/content/directory.cpp` and `src/content/image.cpp` behind one read-only tree interface. Add nested listing and lookup, bounded reads and a shared application descriptor. Validate paths, metadata and entry points. Reject ambiguous matches, escaping symlinks and traversal.
2. Reuse the existing PFS and PFSC readers. Follow directory and extent records to a nested stream, derive geometry from headers and validate offsets including the terminal index entry. Preserve stored blocks and bounded [zlib](https://zlib.net/manual.html) decoding. Reject unknown codecs explicitly. Add a bounded block cache for repeated reads.
3. Expose the logical volume through `src/content/exfat.cpp`. Follow the [exFAT specification](https://learn.microsoft.com/en-us/windows/win32/fileio/exfat-specification) for boot geometry, checksums, directory sets, UTF-16 names, contiguous extents and FAT chains. Limit reads to declared file and volume lengths. Test truncation, cycles, duplicate names, invalid sizes and cross-block reads. Use [MkPFS](https://github.com/PSBrew/MkPFS) as an independent format reference.
4. Test identical generated content as a directory and as an image. Vary the outer filename, stream position, file order and compression mix. Keep other nested filesystems behind the same source contract.

**Pass when** both sources produce the same application descriptor and file digests for A and B, malformed fixtures fail at the correct layer, and the optional local image matches the appendix. No system mount or persistent extraction is needed.

### Step 3 — Build a loader and dependency inventory

1. Extend `src/loader/module.cpp` and the inventory in `src/loader/startup.cpp`. Preserve the plain ELF and wrapper checks. Validate each segment against its actual backing range. Report missing, opaque or unsupported segments with their module identity.
2. In `src/loader/{mapping,linker}.cpp`, plan guest mappings independently of host pages. Validate machine type, load bias, entry, alignment, sizes, overlap and protections. Describe zero-fill ranges and thread-local storage (TLS) in the mapping plan. Use [ELF program headers](https://gabi.xinuos.com/elf/07-pheader.html) and [dynamic linking tables](https://gabi.xinuos.com/elf/08-dynamic.html) even when section headers are absent.
3. Inventory direct and transitive dependencies, imports, exports and relocations. Match imports against the export and service descriptors supplied by the runtime. Return binding records and explicit unresolved entries. Distinguish unresolved startup requirements from deferred calls. Do not substitute backup files or similar names automatically.
4. Add `tests/loader/` cases for shared libraries, rebasing, BSS, permissions, TLS, missing modules, unsupported relocations and a wrapper whose physical offsets differ from ELF offsets. Test a nested module with mismatched ABI and a transitive dependency with multiple unsupported relocation types. Preserve encounter order when reporting the first blocker.

**Pass when** `check` produces stable module graphs for both fixtures, relocations land at expected guest addresses, and a broken module fails before execution. The local image should produce the dependency inventory in the appendix or a precise discrepancy.

### Step 4 — Integrate the selected CPU path and session lifecycle

**First experiment** — Use one Unicorn engine and a shared guest address space. Save separate register state, stacks and TLS bases for two guest threads. Yield at bounded instruction counts and service exits. Keep scheduling policy in the runtime. Run A and B both as raw routines with independently initialized inputs and through the loader, comparing service exits and caller results.

Across 100 reproducible scheduling seeds, require exactly 200,000 locked increments per run, the expected published payload and distinct TLS values after switches. Record a failing seed for replay. Repeat the Step 1B cancellation and timing tests with scheduling overhead included. Confirm that the loop starts before measuring interruption.

Report serialized and parallel results independently. Retain the concurrent atomicity failure as a regression case. A serialized pass qualifies only that diagnostic mode. Before any real execution, verify the selected mode's memory isolation, service and system-call mediation, fault handling and cancellation, plus every required startup binding. If a workload requires unsupported concurrency, stop with that reason.

1. Promote only the tested functionality from step 1B. Define `include/ps5/cpu.hpp` around guest memory, register state, bounded execution and explicit exits for service calls, faults, cancellation and budget exhaustion. Report available capabilities at startup. Keep engine-specific types private to `src/cpu/`.
2. Connect the loader plan, CPU and deterministic clock in `src/runtime/session.cpp`. Add `src/cli/main.cpp` for inspection, checking and headless execution. Keep instruction tracing optional. Preserve a diagnostic backend for reproducible failures when feasible.
3. Move the correctness matrix into `tests/cpu/` and run identical input through the integrated path. Repeat step 1B with the real session boundary, IPC if used, and intended build settings. Review dependency licenses before distributing any linked binaries.

**Pass when** a clean checkout without a private game runs both test programs to a known service exit. A → B → A leaves no stale callbacks or handles, each session can stop, invalid input fails before CPU startup, and integrated measurements support the selected backend's assigned role.

### Step 5 — Implement the guest process and platform services

1. Add `src/runtime/{process,thread,scheduler}.cpp` and `src/services/registry.cpp`. Construct startup arguments, stack, TLS, module initialization order and return paths. Verify the actual guest calling convention, symbol identifiers, structure layouts and errors with small tests.
2. Implement memory allocation, handles, time, event queues, threads, synchronization, module lookup and read-only application files in `src/services/`. Give mapped guest libraries and host service implementations one resolution policy. Use a deterministic scheduler for tests. Verify wakeups, timeouts and shutdown before introducing parallel execution.
3. Run bounded startup traces. Group blockers by missing capability across all programs. For each new API, write a focused test, implement its observable effects, then repeat the trace. Return a defined unsupported result where the guest can handle it. Stop on unknown semantics instead of reporting success.
4. Compare file handles, memory mappings, time and event queues with [shadPS4's kernel implementations](https://github.com/shadps4-emu/shadPS4/tree/main/src/core/libraries/kernel). Use them to identify questions and edge cases. Verify PS5 symbol versions, layouts, errors, timing and side effects independently. Record provenance and license requirements before any reuse.
5. Track the first unresolved call, fault or wait cycle with thread, PC and module context. Advance the step 1D probe one verified call at a time toward a graphics submission. Add new behavior only with a reusable regression test.

**Pass when** both test programs read their own data, synchronize threads and exit cleanly. For each real title, record its furthest verified startup event and next missing capability. Keep the platform work moving when one title stalls.

### Step 6 — Translate guest graphics and validate the first live frame

Start offline work after 1C. Live capture depends on step 5 reaching the graphics boundary. Keep the following proofs separate.

1. **Decode commands.** Move the verified packet reader to `src/gpu/commands.cpp`. Distinguish AGC library calls, command packets and display flips. Track queue order, register changes, indirect reads, address bounds, resource versions, tiling, formats and fences. Stop on unsupported operations with a packet offset. Use hand-built positive and negative cases for known fields and compare against independent recorded observations.
2. **Translate a shader.** Use `src/gpu/shader/` to decode one small vertex and fragment pair into typed operations. Check instruction lengths, operand values, lane masks, interpolation and resource bindings independently. Compare the supported subset with the [AMD ISA decoder](https://github.com/GPUOpen-Tools/isa_spec_manager) where architectures agree. Reject unsupported operations. Check a known shader result before testing rasterization.
3. **Choose the host backend.** In `experiments/gpu/`, run one offscreen clear and textured, blended triangle through the same decoded state. Compare direct [Metal](https://developer.apple.com/documentation/metal/) with validated [SPIR-V](https://github.com/KhronosGroup/SPIRV-Tools) and Vulkan via [MoltenVK](https://github.com/KhronosGroup/MoltenVK). SPIR-V can also feed [SPIRV-Cross](https://github.com/KhronosGroup/SPIRV-Cross) for Metal shaders. Both designs still need a guest decoder and shader translator.
4. **Make the comparison decisive.** Require exact clear colors, agreed interior samples within one 8-bit level per channel, correct fence order and no missing features for the test. Compare cold compilation, warm p95 over 1,000 draws, memory and implementation effort. Choose one passing route. Prefer the smaller implementation if warm timings are within 10% and both meet the frame budget. If neither passes, isolate the first failing stage before adding features.
5. **Capture a live submission.** At the first reachable guest submit, record queue, guest PC, buffer ranges, referenced resource snapshots and synchronization order privately. Replay it offscreen, identify the first divergent or missing state, then trace the live draw through buffer registration and flip. A prior driver sample cannot establish what a game actually submitted.
6. **Integrate one renderer.** In `src/macos/`, implement presentation and resource lifetime. Cache pipelines by shader, state, translator version and device capabilities. Test display resizing, buffer reuse, synchronization and teardown. Extend A and B with different generated draws and expected readbacks.

**Pass when** both generated guests render their expected frames and an actual guest-produced game frame reaches presentation. Record capture, replay and live presentation as distinct results. A host demonstration or prerecorded frame cannot earn a live milestone.

### Step 7 — Add interaction, audio and persistent state

1. In `src/services/{pad,audio,save,user}.cpp`, define controller polling, audio buffers, user identity, storage limits, errors and save transactions. Connect `src/macos/{input,audio}.mm` to keyboard, controllers and host audio output. Add mixing or additional audio processing when a guest requires it.
2. Test controller disconnects, input edges, focus loss, buffer timing, silence, underruns, pause and resume. Drive the test clock and record frame times and audio drift. Keep host callbacks independent of guest memory lifetime.
3. Use atomic save replacement and recovery tests. Exercise two users, two titles, interrupted writes and cold restarts. Leave the source read-only. Verify a failed launch cannot contaminate the next session.

**Pass when** scripted input changes guest state and output, audio plays without an accumulating timing error, and only the intended user and title can reload the save. Repeat A → B → A with rendering, input, caches and persistent state enabled.

### Step 8 — Ship a reusable macOS launcher and compatibility report

1. Add a thin app under `apps/macos/` that registers local sources, displays title, version and last result, and lets users launch, pause, resume, stop and reopen a session. Use the CLI’s runtime and report schema. Handle missing files and updates without discarding saves.
2. In `tests/integration/`, run headless synthetic tests on every change. Add opt-in tests for user-supplied images by path. Separate local evidence from publishable test fixtures. Review signing, entitlements and the selected CPU backend on a clean Mac before packaging.
3. For each title and version, record the highest **observed** milestone and its evidence. Track identified, mapped, executing, first frame, interactive, and save/relaunch separately. Record unsupported services and graphics features even after a successful boot.
4. Measure startup time, median and p95 frame duration, peak memory and audio underruns for a repeatable scene. Compare against the title’s observed target cadence. Profile the limiting subsystem before optimizing it.

**Proposed compatibility check** — Run the first local title through three cold starts, a ten-minute interactive session, an area change and a save/relaunch where available. Repeat with an independently supplied second title using the same build and launch path. Until then, report the first title’s results and mark multi-game compatibility unverified. Restrict compatibility claims to the scenes and behaviors tested.

### Adding the next game

Run `inspect` and `check` on the new source. Compare its required modules, relocations and service versions with the supported capabilities. Run a bounded session and record the first missing behavior. Reproduce that behavior in a small original fixture, extend the relevant shared component, and rerun all previous fixtures and local titles. A game whose requirements are already met should need only a library entry and a test result, with no new source files.

## 4. Effort and uncertainty

These are the original planning ranges for one experienced developer per workstream, with overlap across workstreams. They assume a usable existing CPU engine. That assumption remains unproven. Re-estimate execution work after the serialized experiment. A custom translator, broad compatibility and full game completion are outside these ranges.

| Work | Person-weeks | Main uncertainty |
| --- | --- | --- |
| Complete the initial content and loader subset | 2–5 | Wrapper variants, dependencies and relocations |
| CPU integration and initial services | 6–16+ | Thread semantics, TLS, correctness, performance and missing imports |
| Graphics through one live frame | 12–40+ | Packet semantics, shader variants, resource formats and synchronization |
| Initial interaction, audio, saves and launcher | 4–10+ | Timing, host integration and regressions across sessions |

No calendar delivery date follows from these ranges. Revisit the largest unknowns after the first guest call, first decoded state change and first live submission.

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

**Next private check** — Account for all 3,223 main executable relocations and classify all 17 direct dependencies. Report transitive dependencies separately. The root lookup stopped at `libSceAgcDriver.prx`. Inspect candidates under `sce_module/` and `fakelib/`, including `fakelib/libSceAgcDriver.sprx`. Verify identity, version, ABI and required exports before proposing a binding. A similar filename alone is insufficient.

The dependencies include kernel and C runtime services, AGC graphics, video output, NGS2 and audio output, input, save data, user and system services. Treat these names as inventory. Determine the necessary behavior from the actual calls. The image also contains `fakelib/`, `sce_module/`, `ampr_emu.index` and backup files. Their presence does not prove that the application can boot or that every dependency is available.
