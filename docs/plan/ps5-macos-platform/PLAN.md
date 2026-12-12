# A PS5 compatibility platform for macOS

**Status** — [Step 2 merged in PR #8](https://github.com/coma8765/gta5-port-macos/pull/8). See the [measured results](STEP2.md) and [parallel task ownership](PROCESS.md). The next batch is proposed for review.

Build one macOS runtime that can inspect, launch and report compatibility for different PS5 games. Use ANIMAL WELL as the first private integration fixture. Keep title-specific expectations in tests and select behavior by capability.

**Next milestone** — Run a generated program through an imported service call, copy data safely into guest memory and resume the caller. In parallel, identify what would be needed to bind the private application's startup imports. Keep private inspection disconnected from execution.

### What the merged code proves

| Verified result | Remaining limit |
| --- | --- |
| Release passed 25 checks including four private regressions. The CPU-disabled build passed 12 | A successful report can describe a blocked application |
| Nested sources agree on generated input. The loader inventories all 17 direct dependencies and 3,223 main relocations | Five startup writes and 406 deferred calls remain unresolved |
| Raw and mapped A → B → A match. B calls a fixture library export and observes −22 | The session still depends on fixture-specific addresses, a test trap and one-page segments |
| Serialized Unicorn passed 100 schedules and 100 cancellations. The recorded two-context worst p95 was 5.389 ms | This measures synthetic work. Parallel Unicorn and Rosetta remain disqualified |
| The public C1 packet check and an original offscreen Metal draw passed separately | The draw uses hand-written shaders. No live game submission or translated guest shader has rendered |

### Next batch and exit criteria

These four tasks advance roadmap steps 3–6. They can start from independent fixtures after the integration owner agrees on the minimal interfaces.

| Workstream | Deliverable | Required evidence |
| --- | --- | --- |
| Loader | Typed binding decisions and per-relocation diagnostics | Resolve the correct provider when identifiers collide. Reject a wrong ABI, version or kind and explain unknown fields |
| CPU and memory | Checked guest reads and writes for service handlers | Validate the entire range before copying. Reject overflow, gaps and permission violations without partial writes |
| Runtime services | Per-session registry and one synthetic read service | A generated caller receives the expected bytes and return value, resumes execution and handles an invalid request |
| Offline graphics | Translate a small original guest shader operation | Vary a literal in the input, observe the predicted pixel change and reject an unsupported operation with its offset |

**Integration check** — Preserve the existing A/B regressions, run the new service fixture from directory and image sources, then relaunch A to detect leaked state. Produce a separate read-only report for the private image. Record any remaining blockers, including unknown provider identity. A passing synthetic service test cannot qualify a private launch.

**Later live milestone** — After the Step 4 qualification checks and all required startup bindings pass, attempt one bounded guest start. Stop at the first verified service boundary or earlier blocker. Require the module, guest PC, target identity, stop reason and elapsed budget as evidence. A static inventory alone earns no execution milestone.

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

Use C++20, CMake and CTest in one repository. Keep one CLI and a common session lifecycle for the future app. Keep the five internal static libraries independently testable. The CPU target is optional. The GPU still runs offline, so its runtime connection in the diagram is planned.

### Five internal libraries

| CMake target | Owns | Direct platform dependencies | Standalone test |
| --- | --- | --- | --- |
| `ps5_content` | Directory and image readers, metadata, read-only application tree | None | Identical files through two different sources |
| `ps5_loader` | Module formats, dependency graph, mapping and relocation plans | None. Receives a bounded byte reader | Load a memory-backed ELF without an image reader or CPU |
| `ps5_cpu` | Register state, execution backends, faults and service exits | None. Receives a guest memory interface | Execute a tiny program and return a typed exit without linking services |
| `ps5_gpu` | Packet decoder, state, shader translation and render operations | None. Receives bounded snapshots and a renderer interface | Decode an offline submission without a CPU, OS services or window |
| `ps5_runtime` | Session, guest memory ownership, linking policy, threads, services, scheduling and reporting | Content and loader, optional CPU, future GPU | Run A → B → A against deterministic backends |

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

A future `run` command would create a fresh session with a wall-clock deadline. Offer an instruction limit only where counting is exact. Do not add a private execution path in this batch.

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

Reproduce startup with fixture A and inspect the private entry and its dependency graph separately. Only after the Step 4 live eligibility checks pass, attempt the local entry under a five-second deadline and stop at the first service boundary, unsupported relocation, missing startup dependency or fault. Record the exact reason without inventing successful service returns. A CPU isolation failure blocks the live attempt only.

**Milestone review** — [Step 1](https://github.com/coma8765/gta5-port-macos/pull/2) ruled out both original configurations for live use. Step 2 established a separate serialized diagnostic mode. Retain the original failures and track each mode independently.

### Step 2 — Open multiple content sources without modifying them

**Completed for the [documented subset](../../../README.md).** Preserve the read-only directory and image implementations, bounded [zlib](https://zlib.net/manual.html) decompression, eight-block cache, nested traversal and active allocation bitmap validation. Continue testing checksums, contiguous and FAT-linked streams, UTF-16 names, traversal, truncation, overlapping allocations and cross-block reads.

**Follow-up** — Add a missing up-case table fixture alongside the duplicate-table test. Distinguish structural validation of the [exFAT system entries](https://learn.microsoft.com/en-us/windows/win32/fileio/exfat-specification#72-up-case-table-directory-entry) from full Unicode case matching.

**Regression check** — Content descriptors, file hashes and process plans must match across both sources. Keep the optional private image hash unchanged.

### Step 3 — Build a loader and dependency inventory

Use the [Step 3 runbook](STEP3-RUNBOOK.md) for the lead prompt, parallel assignments, integration order and test commands.

1. Preserve the existing ELF and wrapper readers, physical segment backing, mapping checks, TLS plans and dependency order. Keep unsupported or opaque candidates unbound. Treat constructor order as a plan until initialization is tested.
2. Replace the name-only runtime service map in `include/ps5/loader.hpp` with descriptors carrying the required and offered module, symbol identifier, ABI, version and function or data kind where known. Keep host callbacks out of the loader. Return a guest binding or a precise reason. Preserve ordinary unversioned ELF lookup for the existing synthetic cases.
3. In `src/loader/linker.cpp`, test two providers with the same identifier. Vary one qualifier at a time. Reject ambiguous or incompatible candidates and never satisfy a call with a data export. Keep weak, strong and deferred cases distinct.
4. Add the missing negative-addend regression. For an absent weak symbol and `R_X86_64_64` with addend −3, test the full-width value `0xfffffffffffffffd`. Keep target-address bounds and permission checks separate from arithmetic on the stored value.
5. Extend `ps5run check` to explain each required startup write and deferred call. Retain the target, addend and decision for each write, even if the provider lookup is shared. Keep rejected candidates outside the selected graph.

**Pass when** the generated positive and negative binding cases are deterministic, every planned write lands at the expected address in test memory, and the private report accounts for every record in the appendix. A dependency remains unresolved when the evidence is insufficient.

### Step 4 — Integrate the selected CPU path and session lifecycle

**Baseline** — One Unicorn engine serializes two guest contexts with shared memory, separate stacks, registers and TLS. Preserve the 100-seed regression with 200,000 increments per seed, payload 12,345 and distinct TLS results. Keep the Step 1B launch, timing, permission and cancellation controls. Reject negative or non-finite timing samples before assigning a performance result.

1. Separate privileged loader initialization from service access to guest memory. Give a service only bounded operations that check guest permissions on every page. Test zero length, address overflow, crossing a page boundary and a writable first page followed by an unmapped or read-only page.
2. Verify that rejected copies leave destination bytes and file position unchanged. Deny unknown service exits and direct system calls. Check trap identity and resume PC before dispatch. Test cancellation after both guest contexts make progress.
3. Move the common dispatch loop into the runtime, with scheduling policy independent of the CPU adapter. Keep fixture-specific addresses and assertions in the test harness. Preserve independent raw and loader-backed executions.

**Live eligibility** — Independently verify isolation, system-call and service mediation, fault handling, cancellation, guest startup ABI, initialization and every required binding. A deferred call must either reach a validated target or stop deterministically before use. Keep `backend_unqualified` until these checks are satisfied. Stop with an explicit reason if a workload requires unsupported parallel behavior.

### Step 5 — Implement the guest process and platform services

1. Add a generated fixture C with an imported test read function. Give the session a preopened handle to a small fixture file. Resolve its import through Step 3 and dispatch through the checked Step 4 interface. Keep the test ABI explicit and separate from any claim of PS5 API compatibility.
2. Implement one read handler in a per-session registry. The guest supplies a handle, buffer address and length. Check exact bytes, short reads, end-of-file, error returns, stack preservation and the next instruction observed by the guest. Resolve only virtual handles. Never forward guest paths or pointers to host APIs.
3. Run C with two serialized contexts. Exercise invalid handles, unregistered traps and failed memory copies. Require clean teardown, cancellation and a fresh handle table after restart. Share the same service implementation between both fixture sources.
4. Later, add startup arguments, initialization, memory, clock, threading and event services based on observed requirements. Compare [shadPS4 kernel behavior](https://github.com/shadps4-emu/shadPS4/tree/main/src/core/libraries/kernel) as a starting hypothesis and verify PS5 layouts, versions and errors independently.

**Pass for this batch** — The caller observes the expected result through a real guest return. Negative cases demonstrate the intended fault or error without host-side effects. Keep the next unresolved private binding visible in preflight. Live service execution remains a separate milestone.

### Step 6 — Translate guest graphics and validate the first live frame

The C1 inspection and synthetic Metal test already run independently. For this batch, connect one original, supported shader operation to the offscreen draw. Start with the decoded literal move, compare output against an independent reference and change the input literal without editing the Metal source. Keep unsupported encodings explicit. Full shader pairs, backend selection and live capture remain later work.

1. **Decode commands.** Extend the verified packet reader in `src/gpu/commands.cpp`. Distinguish AGC library calls, command packets and display flips. Track queue order, register changes, indirect reads, address bounds, resource versions, tiling, formats and fences. Stop on unsupported operations with a packet offset. Use hand-built positive and negative cases for known fields and compare against independent recorded observations.
2. **Translate a shader.** Use `src/gpu/shader/` to decode one small vertex and fragment pair into typed operations. Check instruction lengths, operand values, lane masks, interpolation and resource bindings independently. Compare the supported subset with the [AMD ISA decoder](https://github.com/GPUOpen-Tools/isa_spec_manager) where architectures agree. Reject unsupported operations. Check a known shader result before testing rasterization.
3. **Choose the host backend.** In `experiments/gpu/`, run one offscreen clear and textured, blended triangle through the same decoded state. Compare direct [Metal](https://developer.apple.com/documentation/metal/) with validated [SPIR-V](https://github.com/KhronosGroup/SPIRV-Tools) and Vulkan via [MoltenVK](https://github.com/KhronosGroup/MoltenVK). SPIR-V can also feed [SPIRV-Cross](https://github.com/KhronosGroup/SPIRV-Cross) for Metal shaders. Both designs still need a guest decoder and shader translator.
4. **Make the comparison decisive.** Require exact clear colors, agreed interior samples within one 8-bit level per channel, correct fence order and no missing features for the test. Compare cold compilation, warm p95 over 1,000 draws, memory and implementation effort. Choose one passing route. Prefer the smaller implementation if warm timings are within 10% and both meet the frame budget. If neither passes, isolate the first failing stage before adding features.
5. **Capture a live submission.** At the first reachable guest submit, record queue, guest PC, buffer ranges, referenced resource snapshots and synchronization order privately. Replay it offscreen, identify the first divergent or missing state, then trace the live draw through buffer registration and flip. A prior driver sample cannot establish what a game actually submitted.
6. **Integrate one renderer.** In `src/macos/`, implement presentation and resource lifetime. Cache pipelines by shader, state, translator version and device capabilities. Test display resizing, buffer reuse, synchronization and teardown. Extend A and B with different generated draws and expected readbacks.

**Later live-frame check** — Require both generated guests to render their expected frames and an actual guest-produced game frame to reach presentation. Record capture, replay and live presentation as distinct results. A host demonstration or prerecorded frame cannot earn a live milestone.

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

Run `inspect` and `check` on the new source. Compare its required modules, relocations and service versions with the supported capabilities. When eligible, run a bounded session and record the first missing behavior. Reproduce that behavior in a small original fixture, extend the relevant shared component, and rerun all previous fixtures and local titles. A game whose requirements are already met should need only a library entry and a test result, with no new source files.

## 4. Effort and uncertainty

These are the original planning ranges for one experienced developer per workstream, with overlap across workstreams. They assume a usable existing CPU engine. That assumption remains unproven. Re-estimate execution work after the first checked service return and isolation review. A custom translator, broad compatibility and full game completion are outside these ranges.

| Work | Person-weeks | Main uncertainty |
| --- | --- | --- |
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

**Verified private baseline** — Of 17 direct dependencies, 14 had no candidate in the searched paths, two had unsupported wrappers and one had an unsupported library type. The first blocker was `eboot.bin:unsupported_wrapper:fakelib/libSceAgcDriver.sprx`. Three dependencies of the rejected libc candidate stay outside the selected graph.

**Next private check** — Preserve all 3,223 main relocation records. The 2,812 relative writes are planned. The five unresolved startup writes reference four distinct symbol names. Both type-1 writes share one name. For each required write, record what is known about the provider, ABI, version and symbol kind, plus the evidence still needed. Distinct names alone do not establish binding identity. Track the 406 deferred calls separately. Do not infer availability from a similar filename or manufacture successful bindings.

The dependencies include kernel and C runtime services, AGC graphics, video output, NGS2 and audio output, input, save data, user and system services. Treat these names as inventory. Determine the necessary behavior from the actual calls. The image also contains `fakelib/`, `sce_module/`, `ampr_emu.index` and backup files. Their presence does not prove that the application can boot or that every dependency is available.
