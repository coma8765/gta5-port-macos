# Experimental native ARM64 dispatcher

This is a research backend for the checked CPU runtime on Apple silicon. Automatic checked launches with a generated program try compiled guest blocks before FEX translation. It still uses the shared register bank, checked memory, and service scheduler. An ordinary build has no generated program.

[Cold-start probes and replay evidence](arm-cold-start.md)

[Static compilation contract and signed controls](arm-static.md)

## Default combined runtime

[Frame, CPU, memory and service diagrams](arm-frame-flow.md)

[Direct memory experiments and replay results](arm-direct-memory.md)

A generated build runs the optimized native path automatically. Use automatic
selection or the checked FEX selector. Other execution selectors fail with
`arm_runtime_requires_native`. A conflicting component setting fails with
`arm_runtime_configuration`. Checkpoint diagnostics use their own state format.
Use a separate no-header build for reference backends and training traces.
The diagnostic `PS5_EXPERIMENT_ARM_SERVICE_RESUME=verify` remains available.

Rebuild the FEX prefix with the updated code-buffer patch. It reserves the
large JIT buffer at startup so prepared fallback blocks survive growth.

Regenerate private headers before rebuilding. Version 2 emits one optimized
graph per root. Startup text and a graph trace select combined generation.
Use `--arm-runtime` to require both inputs explicitly.

```sh
umask 077
python3 -B tools/arm_native.py --arm-runtime --profile "$REDUCED" --blocks 16000 \
  --warm-sites "$N0_RUN/n0-sites.tsv" --include-startup --warm-fallback-only \
  --startup-text "$RX_BASE" "$RX_TEXT" --graph-trace "$TRAIN_TRACE" \
  --output "$PRIVATE/combined.hpp"
cmake -S . -B "$BUILD" -DCMAKE_BUILD_TYPE=Release -DPS5_FEXCORE=ON \
  -DPS5_CPU=ON -DPS5_FEX_CHECKED_IR=ON \
  -DFEX_ROOT="$FEX_ROOT" -DUNICORN_ROOT="$UNICORN_ROOT" \
  -DPS5_ARM_NATIVE_HEADER="$PRIVATE/combined.hpp"
cmake --build "$BUILD" --target ps5_live
"$BUILD/ps5_live" "$@"
```

Pass your normal live arguments in `"$@"`. Use the same authorized image
for training and replay. Use a fresh build directory.
A single combined header enables service resume and fixed read pages
at first configuration. Existing CMake caches preserve previous settings.
For such caches, set `-DPS5_ARM_SERVICE_RESUME=ON -DPS5_ARM_FIXED_PAGES=ON`
when compatible. Multi-program registries still require explicit service
resume and must keep fixed pages disabled. Every program in a production registry must
support the owner path. A missing owner graph stops the generated primary
launch with `arm_runtime_unavailable`. Fixture and diagnostic builds can
exercise isolated programs with the same positive launch settings.
The combined generator accepts images without qualifying page bridges.
Only verified bridges enter the supplemental table.

### Bounded sessions and checked fallback

A fresh shared session admits the combined program after installing its
executable mappings and before dispatch. The existing ARM owner runs a
bounded quantum up to the next deadline poll. The adapter handles the last
charge of a short quantum, including the poll. Longer slices and
unadmitted images retain checked dispatch. The session scheduler still
owns cancellation, actual waits and wakeups. A worker with an admitted
context parks on a wait. Checkpoint operations retain the previous path.
Compiled scalar helpers still require their original caller, stack, slot,
stub and scheduling proofs. A finite session does not grant those proofs.

A training trace can cover a different part of the executable from the
current workload. To supplement a combined build, add
`--fallback-log "$PRIVATE/session.log"` to the existing generation command.
Use a private detailed log from the same image and layout. This takes
in-image missing PCs from ARM_RESIDUAL and ARM_CALLSITE as compilation
hints. All bytes come from the executable. Expansion follows statically
decoded successors only and stops at unsupported instructions, indirect
exits, publication overlaps or the image boundary. Rebuild the executable
after generation. A compiled address count is not execution coverage.

For one final CPU sample use
`python3 -B tools/arm_runtime_criteria.py "$PRIVATE/session.log" --coverage`.
This checks the last live engine, requires owner execution and zero image
rejections, and compares precompiled ARM_NATIVE charges against **all**
FEX_FRAME guest charges using a 98% threshold. FEX_STATS native work
includes translated blocks. Fallback calls and guest instruction counts
have different denominators. Sequence zero describes startup only. This
check does not validate frames, timing or the separate dispatch criteria.

### Shared-session generation and acceptance

Set `RX_BASE` to the loaded segment address (including load bias) and
`RX_TEXT` to the exact file-backed executable bytes, without a dump
header, page padding or synthesized service code. Keep the profile, N0
inventory and trace from the same build. Regenerate every combined header
in a registry. Combined headers now include the exact RX digest, program ABI
and generator revision. The build rejects old headers missing these fields.

The combined generator validates the full inventory before restricting the
ranked cut, supplemental entries and warm hints to this segment. Partial
overlaps and changed bytes fail generation. Disjoint records cannot supply
native entries or graph edges. In particular, a launcher that installs a
register move before a service return can train a different continuation
from a session that installs only a return. Service tails depend on live
bindings. Leave them to the checked path. Never concatenate trap pages to
the image or edit the emitted span table.

On each text epoch the full range must fit one immutable executable
mapping. The dispatcher compares every required instruction byte, hashes
the entire file-backed range including uncompiled gaps, and checks
supplemental bridges before owner execution. For final acceptance
use fresh cold and warm sessions with the same pinned binary and normal
qualification. Check the final live `ARM_NATIVE` row in each log with
`tools/session_matrix.py`. Both native charges and blocks must be positive.
Also verify the requested flips, input and reference images. A completed
frame sequence alone can come entirely from checked FEX.

### Native program ABI v1

`src/cpu/native_program.hpp` defines the versioned values used by the
linked adapter in `src/cpu/arm_native.hpp`. Combined programs require
ARM64 and NEON. The ABI and compiler revision must both match. Bump the
ABI for a change to bank, exit, service or entry semantics, and the
generator revision for changed lowering requirements. Keep the separate
owner-graph format marker for graph compatibility.

| Part | Contract |
|---|---|
| Image | Loaded base, exact byte length up to 256 MiB, and SHA-256 of that range. The digest identifies the image. Only trusted host code supplies executable bindings. |
| Text and entries | Each table ordinal identifies a guest PC and its immutable byte span or linked block. Every PC must be covered. Duplicates fail admission. The bridge table is sorted, independently checked and owner-only. |
| Ownership | Built-in fixtures can use checked or standalone partial programs. A supplied program requires a complete owner image. Multiple matching programs disable dispatch. |
| State | One session lends a `Bank` with 16 GPRs in x86 order, both halves of 16 YMMs, compact EFLAGS, MXCSR and read-only TLS. Publish next PC, remaining charges and the dirty YMM mask on exit. |
| Exits | Stop, service, yield, cancellation, invalidation, fetch failure, GPU fence and unsupported operation remain distinct. A refused instruction preserves the completed prefix. |
| Services | The v1 scalar service borrows the session callback for one dispatch. Only the checked continuation can consume an INT3 and authorize RET. An interrupted helper publishes the pending C3. The helper cannot retain page grants. |
| Relocations | A record identifies a code offset, target kind and entry or service ordinal. The linked adapter rejects any unresolved relocation. |

`Dispatcher` filters immutable descriptors at construction and selects
one program on a text-epoch change. Owner execution uses the existing
indexed block directly. Internal direct edges still tail-call their
targets and fixed reads still resolve slots at compile time. No descriptor
lookup, hashing or shared ownership operation runs per guest instruction.
Invalidation clears grants and requires fresh image admission. A different
image needs a fresh session before owner execution.

Linked tables have process lifetime. For a trusted in-process provider,
pass an aliasing `shared_ptr<const Program>` whose owner also holds all
code, table and byte storage immutable. The dispatcher pins it across worker
handoffs. A worker synchronously returns before the next owner handoff.
Drain outstanding callbacks, join the workers, then destroy the dispatcher.
Its pin is released after the index and grants. A null pin fails closed.
`Machine`, C++ spans and function pointers stay inside the host adapter.
The experimental warm metadata path below keeps native bindings inside
the signed host. Cache serialization remains separate work in #1130.

For an isolated call-cost check, build `native_fixed_pages_test` with
`PS5_ARM_NATIVE_FIXTURE=ON` and `PS5_ARM_FIXED_PAGES=ON`, then run
`native_fixed_pages_test --benchmark`. It alternates direct calls and
calls through the once-resolved entry to the same synthetic ADD/JMP block.
Both paths check the full charge count, accumulator and fixed-page grant.
The timed samples exclude admission and measure CPU time for the entire
batch. Use a second fixture build with fixed pages off and
`PS5_ARM_SERVICE_RESUME=ON` for the multi-program compiled service tests.

### Experimental warm metadata (#1124)

For a trusted combined owner build, leave both linked header selectors
empty. In the usual checked Release configuration add

```sh
cmake -S . -B "$BUILD" -DPS5_ARM_NATIVE_HEADER= -DPS5_ARM_NATIVE_HEADERS= \
  "-DPS5_ARM_WARM_HEADERS=$PRIVATE/a.hpp;$PRIVATE/b.hpp" \
  -DPS5_ARM_FIXED_PAGES=ON -DPS5_ARM_SERVICE_RESUME=ON
cmake --build "$BUILD" --target ps5_live
PS5_EXPERIMENT_ARM_COLD=1 "$BUILD/ps5_live" "$SOURCE" --execute-session
```

Use ordinary session inputs and limits. Keep the generated
`arm_modules-<index>.bin` files beside the executable. They contain private
guest text, relative entry records and fallback hints. The signed host
contains the trusted entry banks, expected package digests and image
descriptors. The current catalog shares up to eight distinct fixed pages
across headers. An unsupported catalog fails the build.

```mermaid
flowchart LR
    RX[Immutable RX allocation] --> ID[Select one compatible owner]
    ID --> Check[Check package size and digest]
    Check --> Bind[Bind host ordinals and verify text]
    Bind --> Publish[Pin program and publish index]
    Publish --> Drain[Drain callbacks and join workers]
    Drain --> Release[Release index and package]
```

Only the runtime build chooses package names. The loader reads a bounded
regular file into owned storage and checks the same bytes it decodes.
A miss publishes no entry. Each ordinary or bridge relocation must agree
with its signed ordinal and guest PC. The only permitted service ABI is
the checked scalar callback supplied by the current dispatch. Page grants
start empty in each machine and clear on service entry. A changed text
epoch revalidates the pinned identity. A new image needs a new session.

On a hit, `ARM_MODULE` measures four consecutive elapsed intervals.
Lookup includes the complete loaded image digest. Validation includes file
I/O and package hashing. Relocation includes descriptor and span checks,
entry binding and bridge validation. Publication includes the dispatcher
index and pin. The `fixed` and `services` fields identify compiled features.
Confirm actual use with execution counters and the synthetic revocation
test. These intervals overlap CPU preparation and must not be added to it.

The hardened development host rejected a separate ad hoc signed library
under platform library validation. This approach keeps library validation
enabled. It releases package data after the worker and owner handoffs
drain. Native functions still have process lifetime, so adding an optimized
title requires rebuilding the signed host. Startup inventory treats this
build as prelinked. It cannot qualify as an independent warm installation
or a clean cold launch. A platform-approved independently signed code
provider remains open.

Run `cpu.native_modules` to check same-PC owner selection, a crossing
bridge, GPU-only permission changes, worker callback lifetime, and
incompatible or corrupt packages. Compare against an ordinary linked
control with the same owner header and replay inputs.

### Dispatch

After image admission, the native owner selects the combined graph at
each public root. Internal edges retain that selection. Generated code
can carry frame and ordinary data proofs, forward registers and flags on
verified edges, and resume eligible scalar imports. Finite calls and declined admissions enter the ordinary checked
instruction block at the same PC. They cannot use owner-only memory proofs
or compiled imports. There is no second graph.

Run `cpu.native_startup` to check generation and `cpu.native_programs`
to check instruction limits, service boundaries and a failing store.

## Native execution ownership

The image must match under
the finite preparation limit, including any separately generated text across
page boundaries. Finite execution limits, unavailable worker fences and
unmatched images retain checked dispatch. Services and guest timers keep
their normal scheduling and external cancellation.

The native loop owns the resident guest's integer registers, split vector
lanes, compact flags, PC, TLS, FP controls and remaining charges. The guest
stack stays in checked guest memory. A service publishes the controls and
stack pointer. A validated RET can forward controls to the same context.
A switch spills dirty state before restoring the other guest. Host code
writes invalidate prepared text even before the first guest is created.

On a missing entry or a refused operation, the checked frontend gets one
instruction. A refill retries that instruction with the same remaining work.
After retirement, the native loop checks the resulting PC again. A genuine
refusal leaves the reference engine at the exact original instruction.
A blocked child releases engine ownership while parked on its existing host.
The scheduler rechecks the actual wakeup and service result before dispatch.
Only retirement releases that host for slot reuse.

Detailed runs emit cumulative `ARM_OWNER` rows with frame number, native loop
entries, checked adapter entries and fallback requests. Dispatch diagnostics
record `O` for native ownership and `D` for checked adapter selection. Neither
counts as a productive ARM entry. A request may require multiple FEX calls.
Use `tools/arm_runtime_criteria.py --require-dispatch` on the detailed trace.
Compare physical entries and calls to a separate matched control for the
legacy counts. Keep both traces private.

Run `cpu.native_owner` with the generated fixture for exact routing checks.
For the native microbenchmark, run
`python3 -B tests/cpu/native_owner.py BUILD/native_owner_test --benchmark`
under the exclusive host lock on an idle machine. Use separate builds for comparisons.

### Transition profiling

Use the same signed native worker for two complete 181-flip skip-draw
sessions under one exclusive host lease. Set `PS5_FEX_TIMING=1` on both.
Leave `PS5_FEX_TRANSITIONS` unset on the control and set it to `1` on the
second run. Counters-only mode disables the probes. Check admission, source
identity and successful completion before comparing private stderr logs.

```sh
python3 -B tools/arm_transitions.py control.log profiled.log
```

Each `ARM_TRANSITION` row contains the flip number, site class, phase,
call count and nanoseconds since the previous report. Storage is fixed at
two classes by twelve phases. The analyzer reconciles checked and reference
totals with cumulative `FEX_FRAME` counters, allowing for integer conversion
of ticks. It separates startup through flip 1 from subsequent intervals
and reports means, medians, nearest-rank p95, maxima and control deltas.

- `service` marks the same thread resuming at its saved INT3 continuation.
  Initial control and input reads use that match. Checked execution and
  fallback additionally require a live C3 at the first owner lookup.
  Redirected callbacks, ordinary sites and adapter work count as `other`.
- `checked` and `empty` reuse the ExecuteThread timer for positive and zero
  retirement. The two `retry_` buckets isolate calls after memory or vector
  refills at the same remaining budget. Refill handling itself is excluded.
  `reference` reuses the existing fallback timer after materialization.
- `controls` times owner control reads. `registers` covers exports and spills
  without vector writes, including any batched control writes. `mixed`
  covers fused GPR and vector transfers. `vector` covers vector-only imports
  and resident XMM copies. `flags` covers the two checked bridge conversions.
  Aliased registers require no copy. Adapter state transfers are outside
  these owner probes.
- `reentry` and `miss` time the next owner lookup after checked progress or
  reference retirement within a quantum. The site belongs to the preceding
  operation. A hit says nothing about subsequent retirement. The timer
  excludes execution of the target and preceding dispatcher guards.

These are selected costs inside broader timing intervals. Never add them
to engine, service or native totals. Short operations include clock overhead.
Paired deltas include run-to-run noise and reporting overhead. Compare guest
work before inferring any gain. Skip-draw does not measure rendered gameplay.

## Build and run

Use only authorized input and a trusted compiler. The generated header is C++ source. It contains private instruction bytes, as do the resulting objects and executable. Keep the profile, header, build directory, plans and logs outside the repository. Never use a header supplied by an untrusted source.

1. Prepare a checked FEX prefix and [private reduced N0 directory](fex-n0.md) with `blocks.jsonl`. The compiler uses Python 3.10+ with Capstone 5. The N0 collector is unnecessary in the execution build.
2. Generate the combined program and build it as shown [above](#default-combined-runtime).
3. Use the [gameplay replay](fexcore.md) with a scored Unicorn reference. Check explicit and automatic settings against the same inputs and include the final drain. Use a separate diagnostic run for counters.

4. Optional prewarming uses the existing `PS5_FEX_CHECKED_PLAN` with a fresh private file. The first native run records checked compiler entries on later frames that incurred at least 12 ms of compilation. The next run precompiles at most 16,384 hints against live immutable text, bound to the binary, CPU, settings and image. The file is write-once. Mismatched or damaged hints are ignored. This cannot eliminate first-run stalls or guarantee a startup limit. The offline native build is separate. Use a freshly patched FEX prefix for the experimental 128 MiB initial JIT buffer. The experiment uses the existing maximum reservation up front to avoid discarding the lookup map on growth. Each allocation emits `ARM_CODE_BUFFER`. Older prefixes still run with their original buffer growth policy.

5. Optional cold-start hints can be embedded with `--warm-sites "$N0_RUN/n0-sites.tsv"` when generating a profile header. Supply the full N0 inventory from the same run. The generator verifies every reduced record against its original ID, then selects up to 4,096 late first-seen sites absent from the measured profile. This favors code crossed during loading transitions. The private list contains only guest PCs. With the ARM experiment and checked metrics enabled, preparation checks the generated program against current text, filters non-executable and writable targets, and invokes the checked compiler on live bytes. No plan file is required. With a plan, recorded hints run first. `ARM_OFFLINE` reports candidate, submitted and newly compiled counts. `ARM_WARM` includes the entire preparation. Compare cold and warm gameplay separately. These hints add startup work, may be irrelevant to another path and do not guarantee a stall limit.

   To experiment with less startup compilation, add `--warm-fallback-only` alongside `--warm-sites`. After selecting the usual tail, the generator drops exact PCs in the final native dispatch table, including interior resume entries. It keeps all other hints in order without backfilling. An empty result omits the embedded list. A separately supplied checked plan still applies. This option defaults off and changes only the header's hints. A native entry can still decline execution and require on-demand FEX compilation. Compare first-frame preparation and compilation, later frame peaks, dispatch counts and guest results with the original header.

   If the filtered list is empty and there is no `PS5_FEX_CHECKED_PLAN`, the ordinary no-hints path emits neither `ARM_OFFLINE` nor `ARM_WARM`. The runtime preset still measures image admission and emits `ARM_WARM` with checked metrics enabled. The runtime criteria checker requires `ARM_WARM` and reports the evidence as unverified. A missing record cannot establish zero preparation time.

The compiler ranks profile shapes by retired instructions. It also accepts `--raw PATH --base ADDRESS` for one executable range. It rejects contradictory bytes and overlapping supported instructions. The profile helps select code and cannot grant permission to execute it. After each code generation change the dispatcher compares all compiled spans with immutable guest text. A mismatch disables the entire program until revalidation. Unsupported operations, missing blocks, declined guards and short budgets without an interior entry resume checked execution.

### Include code published before the gameplay window

Add `--include-startup` alongside `--profile` and `--warm-sites` to compile additional shapes recorded by N0. For example, generate the private header with

```sh
python3 -B tools/arm_native.py --profile "$REDUCED" --blocks 16000 \
  --warm-sites "$PRIVATE/n0-sites.tsv" --include-startup \
  --graph-trace "$PRIVATE/path.bin" --graph-offsets --output "$PRIVATE/expanded.hpp"
```

Omitting the new offline option keeps the original program. The full table records publications throughout the application, including startup. It has no per-site execution counts before the measured window. The compiler first selects the same gameplay inputs with `--blocks`, then appends distinct supplemental shapes with no assigned retirement weight. This does not change the fallback precompile hints.

Every reduced record must agree with its full-table ID, start, instruction count and bytes. Conflicting bytes or overlapping decoded instructions reject the extension. Empty shapes, entries beginning with a service trap, incomplete decodes and incorrect counts cannot supply supplemental code. Existing instruction lowering determines the supported portions. Checked side exits still handle gaps. The compiler retains the original lookup entries when additional code changes block boundaries. Graph selection and executable validation can still change. Compare the full replay as well as the steady window.

The extension rejects inventories above 262,144 distinct shapes, 16 MiB of distinct shape data or 1,048,576 distinct decoded instruction addresses. It accepts at most 65,536 extra shapes and 262,144 declared extra instructions. Larger programs increase offline build time and binary size. No part of the offline build is included in runtime compilation timers.

### Check conditional fallthroughs and direct call continuations against a separate image

Add `--startup-text "$RUNTIME_BASE" "$PRIVATE/text.bin"` to the preceding command to supply one raw file-backed executable segment from the same authorized build. Use its loaded guest address and file bytes, up to 256 MiB. The input and generated header must remain private. The normal `--include-startup` path and its instruction count checks remain unchanged.

The compiler checks every intersecting N0 publication against the segment. A partial overlap or a byte mismatch rejects the input. A complete, count-matched publication ending in a compiled conditional branch or direct call can lead to a gap. For a direct call the compiler considers only the return address immediately after the call. Indirect calls cannot seed a gap. The runtime still validates the actual return target from the guest stack.

A recorded byte extent bounds the initial sequence. The compiler decodes those bytes independently from the image and accepts only a complete straight-line sequence of up to 16 supported instructions. It skips already covered addresses, including reduced rows below the gameplay cut.

Only a direct call continuation that consumes its entire extent in fewer than 16 instructions can add one more instruction. The compiler decodes it from the same executable segment. It must be supported, fall straight through and end exactly at an existing compiled block start backed by a complete, count-matched publication. No published start or publication byte may lie inside that instruction, including evidence from empty or rejected records. A failed extension leaves the verified sequence intact. Newly added entries cannot seed further extensions.

The extra instruction counts toward both the 16-instruction sequence limit and the shared limit of 1,024 new instructions. Each added instruction receives a cold entry with zero profile weight. Conflicting evidence or an empty result fails generation.

The runtime checks immutable text as usual. Fallback handles the end of the new sequence and any declined instruction. Check charge counts and the live replay separately. A candidate entry in the header does not guarantee a successful execution.

### Compile an instruction that crosses two executable pages

Add `--page-bridges` to the `--startup-text` invocation for the native runtime
experiment. An N0 publication can count a final instruction while omitting
its bytes when it crosses a 4 KiB page boundary. The compiler requires
a fully decoded prefix exactly one instruction short, an existing compiled
fallthrough, and a complete, count-matched publication at the next compiled
block. It decodes one supported straight-line instruction from the separate
image. Any overlapping publication, even an empty record, excludes the gap.
Generation requires at least one qualifying gap.

If the gameplay selection omitted the entire prefix, the compiler can add
it to the same entry after an existing compiled fallthrough. The preceding
publication must be complete and count-matched. The prefix must be isolated
from other publications and decode fully to supported straight-line code.
Only after such a prefix can the crossing instruction also be a direct CALL.
Both callee and return must have complete, independently compiled entries.
The ordinary stack guard applies and RET reads the live return address.
Including the page crossing must reproduce the declared count. Each entry
is limited to 64 instructions and the table to 1,024 instructions in total.

The compiler emits a separate table and keeps the original entries, direct
edges, warm hints and validation spans intact. Admission also checks the full bytes across
both immutable pages. Only the admitted dispatcher uses this table on a
lookup miss. Each instruction uses its ordinary guards and costs one charge
on retirement. Continuing across the gap within a productive ARM entry
does not add another entry. Refused operations retain checked recovery.

### Train the CPU compiler on a private replay

Choose a training interval before the scored frames. Set `AFTER` and `END` to positive decimal frame numbers with `AFTER < END`. The training build resets LLVM counters after `AFTER` and dumps them after `END`. Keep the program header, build options and replay inputs identical between training and evaluation. Use two new build directories and an absolute private output path.

In a shell supporting arrays, put the usual CMake arguments from above in `BUILD_ARGS`. Put your existing live arguments after the executable in `LIVE_ARGS`, including `--execute-launch`, `--experimental-fexcore`, `--experimental-realtime` and `--realtime-frames "$END"`. Use fresh paths for the launcher's own outputs. Keep the usual ARM runtime environment and pass a known-good Unicorn stderr log covering the same prefix.

```sh
umask 077
cmake -S . -B "$TRAIN" "${BUILD_ARGS[@]}" -DPS5_FEXCORE=ON \
  -DPS5_CPU_AUTO_PGO=OFF -DPS5_CPU_PROFILE_GENERATE=ON \
  -DPS5_ARM_PROFILE_WINDOW="$AFTER:$END"
cmake --build "$TRAIN" --target ps5_live
python3 -B tools/arm_profile.py \
  --window "$AFTER:$END" --reference "$REFERENCE/stderr.log" --output "$PROFILE" \
  -- "$TRAIN/ps5_live" "${LIVE_ARGS[@]}"
cmake -S . -B "$EVAL" "${BUILD_ARGS[@]}" -DPS5_FEXCORE=ON \
  -DPS5_CPU_AUTO_PGO=OFF -DPS5_CPU_PROFILE_GENERATE=OFF \
  -DPS5_ARM_PROFILE_WINDOW= -DPS5_CPU_PROFILE_USE="$PROFILE/cpu.profdata"
cmake --build "$EVAL" --target ps5_live
```

The wrapper requires a trusted local `ps5_live` beside its CMake cache. It keeps the working directory and live settings, directs LLVM output to a new private directory and captures both logs. It checks process success, the reset and dump sequence, generated ARM activity and the reference frame counters. Only the raw profile for the directly launched process goes to `xcrun llvm-profdata`. Keep all files private. Use the evaluation build for separate replay correctness and performance checks. Matching counters alone cannot establish image or terminal-state equality.

### Include service execution in a manual CPU profile

Add `-DPS5_ARM_SERVICE_PROFILE=ON` to the training and evaluation commands
above to include `src/runtime/session.cpp` and `src/runtime/dt_init.cpp`.
The switch defaults to off. It requires Clang, the FEX backend, a private
native program and manual profile generation or use. The frame boundaries
in `bounded.cpp` stay outside the instrumentation. The two service files
use the same merged profile as the CPU adapter. Replacing it invalidates
both objects. The build treats missing and stale profile diagnostics for
these files as errors.

For a controlled comparison, train once with the switch on. Use that
profile for two fresh evaluation builds, one with the switch off and one
with it on. Keep the CPU adapter, native program and runtime settings
identical. Check both application outputs against the reference before
comparing gameplay frames outside the training window. Include service
time, engine transitions and final drain in the comparison.

## Live execution without a frame deadline

Generated live builds use clockless execution after admission. A guest running without a wall-clock deadline can take longer than the ordinary slice. Keep host cancellation available.

The launcher sets `PS5_EXPERIMENT_ARM_CLOCKLESS=all` automatically. The live launcher checks its finite preparation deadline first. Admission requires launch mode, an active ARM dispatcher, the normal upload timeout, a nonzero dispatch limit, dynamic graphics, submission continuation, upload slices, preserved join time and a cancellation token that can still stop the launch. Qualification and preparation-only runs keep their limits. Supplying `all` to a session with a finite deadline leaves that deadline intact.

Generated launches preserve cancellation, instruction and dispatch limits, service and stop addresses, faults, GPU dependencies, host timing measurements and guest-visible clocks. A later finite request restores deadline checks.

### Verify the selected scope

Use matching inputs on the reference and generated builds. Compare charged guest work, frame records, output hashes and terminal state. With detailed timing, `ARM_DEADLINE` and `ARM_DUE` report the frame number, actual deadline clock reads and bypassed reads. The former covers the checked adapter and the latter covers FEX preparation and polling. For an admitted `all` launch check for zero reads in both streams starting at frame one. A native span can skip a polling location entirely, which also omits that location from the bypass count.

Measure fallback independently. Subtract consecutive cumulative counts, using zero before frame one. Take native entries from the third number after `ARM_NATIVE` and fallback calls from the fourth number after `FEX_FRAME`. Divide fallback calls by the sum of both counts for each nonempty frame. Report the peak as well as the aggregate. A change to deadline handling can reduce native entries and raise the ratio even when fallback calls stay constant. This ratio does not measure time. Use separate counters-only launches for timings.

### Verify internal transfers and checked calls

The normal build has no dispatch trace. For a separate diagnostic build,
add `--dispatch-stats` to the existing program generation command and
`-DPS5_ARM_DISPATCH_STATS=ON` to CMake. Every program in a registry needs
the instrumented header. Use the checked primary ARM path with
`PS5_FEX_TIMING=1`. Keep this binary, its generated program and the event
stream private. Use the ordinary header and a separate build without the
option for timings.

For a self-contained check, use `-DPS5_ARM_NATIVE_FIXTURE=ON` in place
of a private header. Build `arm_native_test` and `native_graph_test` and run
`ctest -R '^cpu\.(arm_native|native_graph|arm_runtime_criteria)$'`.
The graph fixture checks a conditional loop, CALL and RET, an indirect
jump and an overwritten live return word. It compares registers, flags,
the complete data and stack image, retired work and the exit reason with
a synthetic oracle. The adapter test compares with Unicorn and checks
that a service after a fully generated run requires no checked fallback.

Each detailed frame emits three records. `ARM_DISPATCH` contains the frame
number followed by counts for that frame in this order.

| Fields | Meaning |
| --- | --- |
| `local tails` | Guest transfers inside a generated path and linked transfers to other generated blocks. Entry and resume wrappers are excluded. |
| `lookup_hits lookup_misses` | Target resolutions inside the native loop. A lookup can reach a stop or service guard. A miss alone does not imply fallback. |
| `outer entries` | Checked adapter invocations and productive ARM entries. One adapter invocation can execute multiple entries. |
| `checked retries empty` | All checked FEX calls, calls after a data or vector refill with no intervening work, and calls retiring zero instructions. The last two are overlapping subsets. |
| `reference` | Reference-path fallbacks, including stream-store assists, corresponding to the fallback call count in `FEX_FRAME`. |

`ARM_TRANSFERS` contains per-frame counts in this order.

| Fields | Meaning |
| --- | --- |
| `frame graph_local fused_local` | Frame number and committed edges within graphs and fused call paths, counted separately. |
| `tails dynamic` | Linked guest edges and unresolved transfers, including checked gaps. Sum these for transfers leaving generated functions. Stop targets, service targets, INT3, wrappers and guard retries are excluded. |
| `budget refusals` | Native dispatches ending on exhausted budget or a refused instruction. These count outcomes separately from edges. |
| `graph_entries graph_charges resume_steps` | Graph invocations admitting at least one block, instructions retired there, and instructions retired in shared continuations. A service refill adds no steps. |

For two static workers run `tools/arm_qualification.py --static-pair`
with the baseline and candidate timing directories followed by their
diagnostic directories in the same order. The report divides outgoing
transfers by total guest charges in the scored window and scales the
result to one million charges. The graph-local percentage uses all
counted edges as its denominator, including fused edges.

`ARM_DISPATCH_TRACE` contains the frame number and one event string.
`D` enters the adapter, `A` returns productive ARM work, and `U` selects
reference fallback. `F` and `Z` are productive and empty checked calls.
`R` and `E` identify the same outcomes on retries. A dash means no events.
An overflow beyond 4 MiB in a frame invalidates the trace.

```sh
python3 -B tools/arm_runtime_criteria.py "$DETAIL" --first "$FIRST" --last "$LAST" --require-dispatch
```

The checker reconciles the event counts with the frame counters and
the cumulative deltas from frame one, including startup. Only productive
ARM entries and all checked FEX calls contribute to the denominator.
A missing record, inconsistent trace or empty denominator leaves the
result unverified. A frame with a FEX share of exactly 1% fails.
Check frame identities, output digests, guest work and terminal state
against checked execution separately.

### Observe ordinary service transitions

Configure a separate native diagnostic build with `-DPS5_ARM_SERVICE_PROBE=ON`.
Run the usual detailed live ARM launch with `PS5_EXPERIMENT_ARM_SERVICE_PROBE=1`.
Counters-only and non-native launches emit no probe rows. This study leaves
dispatch, guest reads and checked returns unchanged. Exclude it from timings.

Each submission emits one `ARM_SERVICE_PROBE` row. Match `calls` and `checked`
to the sums of the frame's `ARM_SERVICE` rows. Among checked returns, `drain`
counts ordinary imports reached inside the single-runnable service loop.
`owner` requires the matching paused resident context and lazy state support.
`banks` further requires a generated ARM predecessor with compact flags and
supported floating-point mode, pending registers and all vector lanes live.
`math` selects untraced register-only scalar families within `banks`, excluding
the general float family with output-pointer variants. `pending` and
`math_pending` count the respective subsets with GPU publication outstanding
on entry. An outstanding fence need not overlap any service operand.

These are upper bounds for a continuation restricted to those conditions.
The probe cannot prove a safe return, guard reuse or elapsed savings. Compare
guest work, outputs and terminal state against a run with the flag unset.

### Check a proposed register-only return

Add `PS5_EXPERIMENT_ARM_SERVICE_SHADOW=1` to the detailed probe launch above.
The shadow records the existing operand reads on the paused owner. The ordinary
handler and checked RET still run once. No new guest loads or alternate
continuation are issued. The arithmetic result comes from the handler, so
this checks the transition only. Keep this build out of timing comparisons.

For each submission, match the `ARM_SERVICE_SHADOW` frame number to the
probe. Read the counts in the following order.

* `entered` counts untraced scalar candidates at the stack guard. `guarded`
  counts those that passed the ordinary caller, binding, frame and budget checks.
* Deduct `owner_declines`, `charge_declines`, `operand_declines` and
  `other_declines` from `guarded` to obtain `eligible`. Admission requires
  a charged native predecessor, the paused owner, the observed stack target,
  live slot and stub, and a readable register bank. Pending GPU work requires
  active page fences and successful reads of the specific operands.
* `eligible` equals `ret_declines` plus `matched` plus `mismatches`.
  `pending` and `matched_pending` count the GPU-pending subsets of
  `eligible` and `matched`. A declined checked RET supplies no proof.
* Require zero mismatches and report coverage against the probe's `math`
  count. A match checks the published stop, register state, scalar transfers,
  one tick of RET budget and the expected service and continuation counts.
  A mismatch is reported without changing guest control flow.

Compare a full replay with a control, including per-frame service counts,
terminal state and rendered outputs. Matching this observation leaves
arithmetic accuracy and the safety of any future scheduling change open.

## What runs where

* Direct branches and calls use compulsory tail calls. An indirect edge reads a guest target and uses the compiled lookup table. A predicted return still has to match the actual stack slot. When the profile contains an interior entry, a separate cold path handles every instruction boundary of that block. A short budget enters that path with individual access checks and exits exactly at the cut. A guard failure publishes only the completed prefix.
* For a direct call with a straight-line callee and continuation ending in returns, optionally including one outer caller, the generator can check the stack and one other input range before publishing changes. Every store remains ordered. A store via a different base invalidates all forwarded stack values. Every return reloads the guest slot. A failed initial proof uses the ordinary generated blocks. Return sites with more than four candidate continuations can use eight dispatch-local hints. Both the slot and the actual checked target have to match. If the loaded guest address exactly matches a compiled continuation in a verified executable span, that proof covers its executable mapping until the end of this dispatch. All other targets still require a live executable check.
* A window borrows a slice of a host allocation. The generation, access width and write permission are checked. Protection changes, GPU fences and mapping rollback invalidate grants. The compiler can check one bounded range for fixed offsets from an unchanged register, including tracked stack adjustments. RSP and RBP have separate cached writable ranges for the lifetime of one dispatch. Each access still checks its full extent. A miss uses the normal permission and generation checks. Interior resumes go through individual checks. No arbitrary guest pointer becomes a host pointer. The engine still maps guest RAM for fallback.
* The first guest uses the owner thread. Additional guests have persistent workers, released after join or retirement. The scheduler transfers exclusive engine ownership synchronously. Initializers and exit callbacks run on the owner. Pending GPU callbacks retain owner affinity. This does not enable simultaneous guest execution. With lazy state enabled, services can read resident XMM0 and XMM1 and update XMM0 only while the matching full vector bank is live. Missing lanes require materialization.
* Native blocks enforce cancellation, guest stops and the caller's instruction budget. They contain no clock reads. The adapter uses the existing wide poll phase for a finite caller timeout. Session budgets and the checked fallback still apply.

### Host affinity across GPU fences

Generated builds keep a child on its host while GPU writes are pending. A disjoint access
leaves the fence intact. When the engine must retire GPU writes, the worker
parks while the session owner performs the existing synchronous retirement
and callback. The worker resumes after publication or receives the original
exception. Nested writeback on the owner is supported. Recursive guest
dispatch and host release during the handoff are rejected.

In `ARM_NATIVE_THREADS`, a child handoff counts once.
`gpu_owner_runs` counts whole quanta redirected to the owner. Engine access
remains serialized, including during GPU publication.

Host reads under the ARM experiment synchronize pending GPU writes before consulting the immutable text cache or the shared RAM backing. A direct data read requires the full range to fit in one readable shared allocation below the guest address limit. The engine copies the bytes immediately and retains no host pointer. Reads across allocations and hooked tails continue through Unicorn. The single-page exception for privileged instruction reads is described below. Host writes keep the existing invalidation path.

A direct service call can reuse its verified immutable CALL and PLT bytes for the current image epoch. The slot, stub, frame, binding and return checks remain live. While paused at a service trap, the ARM adapter can copy a two-byte stub or an eight-byte slot or return address from one readable shared page. It checks pending GPU writes and publication failures first. Every decline follows the original read path, including cross-page reads, hooked tails and GPU synchronization. No mutable service value or host pointer survives the read. The next guest quantum or checked return clears the pause state. The source SMEM planner may also borrow shader bytes for the duration of its synchronous walk. The first FEX fallback after a generated prefix receives a one-instruction budget so it can return to an available native successor quickly.

With the source SMEM collector and an active native ARM dispatcher, set `PS5_EXPERIMENT_ARM_SMEM_SCRATCH=1` to reuse planner storage between draws within each pass. Each shader starts with empty reachability and payload flags. The planner computes fresh register state on first reach and charges all code and work budgets as usual. The combined runtime enables this automatically.

### Checked service continuations

Build the private program or CPU fixture with
`-DPS5_ARM_SERVICE_RESUME=ON` (automatic for new single combined builds). Enable native primary
execution and `PS5_FEX_LAZY_STATE=1`. In the same binary use
`PS5_EXPERIMENT_ARM_SERVICE_RESUME=verify` for correctness, `1` for
normal execution. The signed fixture test is
`ctest -R '^cpu[.]native_service_resume$' --output-on-failure`.

A generated service exit can offer its exported EFLAGS and MXCSR when
the full register bank remains resident. The original checked C3 must
reread the stack and successfully commit on the same primary owner.
The resulting RIP and preserved controls can replace the next dispatch's
register reads once. The host FP mode is still checked. Guest code,
mapping and permission checks run at the new RIP. No code pointer or guest
memory value is retained. A failed return, context switch, spilled bank or
intervening control write prevents reuse. A zero budget, cancellation or
expired deadline consumes the opportunity even when no instruction runs.
The scheduler, service body, checked return and next dispatch stay separate.

`ARM_RESUME_CONTROLS` reports cumulative counts at executor destruction.
`offered` counts eligible native service exits, `resumed` counts reused
RIP/EFLAGS pairs and `mxcsr` counts avoided FP-control imports. A
continuation can stop or fall back before an FP check. In verification
mode the engine independently reads all three controls from Unicorn
before reuse and fails on any mismatch. Require a positive `resumed`
count equal to `verified` in this mode. Compare complete signed replays
including scheduler transitions, outputs and final state in both orders.

### Compiled scalar imports

Combined generation includes compiled services. For a standalone build
add `--compiled-services` to the usual program options. Build with `-DPS5_ARM_SERVICE_RESUME=ON`. The
generated hooks run after admission. The live launcher supplies
clockless execution, page spans, worker fences, shared inputs, SMEM scratch,
lazy state and service resume. The diagnostic `verify` mode disables compiled
calls so that the continuation can be checked independently.
The launch retains its preparation deadline until the loaded text matches.

Only the ordinary single-runnable main-thread drain can lend the CPU a
prepared `sinf` or `cosf` binding. The live generated PLT exit must match
the immutable direct CALL, jump, slot, stub, TLS and stack word. The CPU
may inspect a single-page instruction on execute-only text without granting
guest data reads. It drops borrowed ranges and checks cancellation and the
remaining budgets.
Tracing, finite deadlines, nonfinite inputs and overlapping GPU writes
take the ordinary path. Disjoint pending writes require active page fences.
The existing scalar helper replaces just the low float in XMM0.

Before the helper, a decline leaves the import trap unconsumed. After it,
a failed live return check leaves the guest RET pending. After a committed
RET, dispatch continues at the actual target even when it lacks a generated
block. A successful call charges the trap and preserves the separate logical
return and caller quanta. Internal transfers add no ARM entries. Detailed
logs emit `ARM_COMPILED_SCALAR` with completed and pending counts per frame.
The outer clock charges the helper body once as service time.

For the synthetic comparison use `-DPS5_ARM_NATIVE_FIXTURE=ON` with service
resume enabled and the default page and tracing options. Run
`cpu.native_service_xmm`, `cpu.native_service_calls`,
`cpu.native_service_resume` and `runtime.native_scalar_calls`. On an idle
host under the exclusive benchmark lock, run the signed Release
`native_service_resume_test --bench checked` and `--bench compiled` in both
orders, then repeat with `miss` appended to each. Each process measures
100,000 complete synthetic calls, including the ordinary path on a miss.
Use separate detailed and upper-only lag-one replays for application results.

### Worker-local register checks

Build with `-DPS5_ARM_WORKER_SHADOW=ON` and a native program or fixture.
Set `PS5_EXPERIMENT_ARM_WORKER_SHADOW=1` alongside primary native execution.
Both switches default to off. The signed `cpu.native_threads` fixture checks
the runtime switch, context switches, service writes, GPU fences and host reuse.

Each child host keeps a thread-local copy of its last returned GPRs, YMMs,
RIP, FS base, EFLAGS, MXCSR and x87 control word, including pending FEX writes.
On the next eligible handoff it compares that copy with the active context
before execution. Register writes by the owner, resets, host release and
owner-routed child quanta break the chain. The checked engine retains exclusive
ownership. The copy never restores registers or affects guest decisions.

At shutdown `ARM_WORKER_SHADOW` reports successful `snapshots`, those with
`pending` state, eligible `resumes` and the subset requiring context `restores`.
Require nonzero coverage and zero `unavailable` and `mismatches`. A mismatch
can also indicate disagreement with the public registers at exit. These
diagnostics add register reads and cannot establish concurrent execution,
guest memory equivalence or a speedup.

With pending FEX writes, `ARM_WORKER_COHERENCE` reports `checks` of the
duplicated stack pointer and `vectors` counting clean, live YMM slots
compared in full. Both child entry and exit qualify, even after an owner
write broke continuity with the previous snapshot. Dirty slots belong to
FEX and inactive slots can contain stale values. Require `rsp_mismatches`
and `vector_mismatches` to be zero. Each pending check with any disagreement
adds one to the shadow mismatch total, independently of the exit and resume
checks. Zero checks give no evidence about lazy state.

### Entering services and fallback code

With the ARM experiment enabled, a continuous dispatch starts with the compact guest flags. Generated blocks pass this word to one another. If only generated blocks retire, the adapter exports CF, PF, AF, ZF, SF and OF from the word and preserves the other guest flags. Before the first handoff to checked code it materializes the FEX state. FEX then owns the arithmetic flags for the remainder of that dispatch, including retries. A failed attempt that retires nothing does not publish its speculative changes.

The engine can already inspect executable text while validating a service call. After synchronizing pending writes, a privileged read wholly inside one nonwritable executable page can use the shared backing directly if the existing cache and readable mapping paths miss. A crossing or unavailable page uses the existing backend. Guest data access still requires read permission. No pointer survives the read.

The fixture tests `cpu.native_service_xmm`, `cpu.native_service_calls` and `cpu.native_service_calls_no_fences` exercise these transitions. The service-call tests check the route with fixture-only counters. Normal release builds omit these counters.

### Shared host stores and service permissions

Set `PS5_EXPERIMENT_ARM_HOST_SPANS=1` in a native host-thread launch to
reuse one ordinary and one GPU-visible data mapping. This experiment is off
by default. A record stores the address interval, permissions and visibility.
No payload or host pointer survives an access. A reuse requires full containment
in an ordinary data mapping and the requested permissions. Map, unmap, protection
and publication boundaries revoke the records.

CPU-writable storage can be read-only for the GPU. A cached GPU write
requires both CPU write permission and matching GPU access. Unbacked
sparse pages can provide zeroes to GPU reads. They never populate the
cache. Reads crossing a sparse boundary still visit all segments, and
replacing the sparse table invalidates cached permissions.

Set `PS5_EXPERIMENT_ARM_HOST_SPANS=pages` to retain those two records and
allocate a second table with 512 entries (12 KiB on arm64). The first
requested 4 KiB page selects a slot. The full interval and permissions
still have to match. A collision evicts an entry. A full match can also
prove a GPU request must fail, for example a write to read-only GPU data
or a read of CPU-only data. Failed lookups never populate the table.
Both modes require native host threads.

Guest stores preflight the whole interval. After any overlapping GPU
publication they check it again before modifying memory, including when a
callback arms a second overlapping publication. A masked vector store
checks only enabled lanes. It retires overlapping publications and
rechecks every enabled lane after each callback before writing the first
byte. A permission fault leaves the entire store uncommitted.

A direct host store requires
a current writable, readable, nonexecutable shared allocation. Hooked tails,
cross-allocation stores, executable pages and privileged writes to read-only
memory use the backend. Pending GPU writes still participate in the byte
hazard check and page fences.

Build with `PS5_ARM_HOST_SPAN_STATS=ON` to emit `ARM_HOST_SPANS` during
detailed native profiling. Each row counts CPU data checks, GPU visibility
checks, hits on the respective checks, host write attempts, direct writes and
bytes written directly since the previous report. This includes host
publication. The `enabled` field is 0 for off, 1 for two records and 2
for the extra table. A hit avoids one permission walk. The `gpu_hits`
field includes cached refusals. Subtract `gpu_denied` to count cached
approvals. The counts cannot establish
the fraction of a frame spent in mapping or validation. Time a separate
build with statistics off.

With `PS5_ARM_NATIVE_FIXTURE=ON`, run `cpu.native_host_spans` and its
`_no_pages` variant. Build `native_host_spans_bench`
explicitly to exercise synthetic list and scratch sequences. It checks
contents and publication ordering and retains fixture-only counters.
Use the same binary with the switch unset, set to `1` and set to
`pages`. The `--reverse` option reverses workload and publication order.

## Measurement

`ARM_NATIVE` reports cumulative probes, productive entries, generated instruction charges, block attempts, text validations and rejects, FEX retirements and detailed nanoseconds after the sequence. Use frame deltas. Divide actual generated charges and FEX retirements separately by total guest charges. The remainder includes service traps and reference work. The legacy native counter pools multiple engines. Measure FEX call share as FEX entries divided by FEX entries plus productive native entries. Call share and instruction share have different denominators. Neither estimates elapsed time.

`ARM_NATIVE_THREADS` reports worker creations, handoffs and GPU-owner exceptions. `ARM_WARM` reports startup compilation included in the first cumulative `FEX_COMPILE` sample. Only add preparation wall time less overlapping compiler time. Detailed runs also give `ARM_RESIDUAL` for the top twelve fallback sites per frame, `ARM_CALLSITE` for up to 32 sites ranked by call count (frame, PC, calls, zero-retirement calls, retirements, native entry present), and `ARM_SERVICE` grouped by service and operation. Detailed mode also emits cumulative ARM_LINKS with the sequence, specialized frame entries, shared return probes and successful predictions. These records are private diagnostics. Subtract nested engine time before attributing service costs. Use the outer engine interval including handoffs and transitions, then the full retirement-to-retirement frame interval, to evaluate gameplay.

### Private block traces

For a separate diagnostic build, set `-DPS5_ARM_TRACE_FRAME=N` with a positive frame sequence. The default is `OFF`. Frame 1 includes native execution before the first frame report. Use the normal native launch with detailed timing (`PS5_FEX_TIMING=1`) and `PS5_ARM_PRIVATE_TRACE` pointing to a fresh file in a private directory. Keep the trace out of source control and avoid timing comparisons with this build.

The binary input to `--region-trace` contains little-endian 64-bit guest PCs. Each successful block entry contributes one PC, even if a later guard refuses. Zero ends each dispatch with at least one such entry. The limit is 8,000,000 words including delimiters. At the selected frame report, the recorder publishes a complete file with mode 0600 and never replaces an existing destination. Empty, oversized or failed recordings leave guest execution running and report a diagnostic without the path or PCs.

### Profile-guided regions

For an optional second build, pass `--region-trace "$PRIVATE/entries.bin" --regions 64` to the generator with the same profile. Use a new output header. The trace only determines which paths to compile. The generator ranks sequences of 4, 8, 12 or 16 blocks observed at least twice with 80% confidence at the starting PC. Zero separates dispatches. It skips existing specialized frame blocks and limits each path to 128 guest instructions. The default limit is 64 regions and the maximum is 512. Omit the trace to retain ordinary block code. Timing builds should leave `PS5_ARM_TRACE_FRAME` off.

A region can keep scalar state local until the first divergent edge, declined instruction or normal exit. Entry requires a sufficient instruction budget, no stop or service in any covered block and a complete proof for grouped stack slots. Otherwise ordinary dispatch applies. Cancellation stays at every block. Indirect branches and returns check the actual target. A predicted continuation never replaces the stack load. Guest writes remain visible. Every exit publishes the completed prefix, including the next PC and remaining budget. The scalar write masks must stay in sync with the instruction lowerers. Update the differential forms when adding an implicit register or flags effect.

Detailed timing logs include cumulative `ARM_REGIONS` with sequence, nonempty region entries, block attempts and actual guest charges in regions. Divide charge deltas by guest charges over the same frames to measure live execution. These counts exclude paths declined before entry. `ARM_LINKS` only counts ordinary return predictions. Compare against a separate FEX control and the previous generated version.

### Connected graphs

With the same private trace and profile, replace the region arguments with `--graph-trace "$PRIVATE/entries.bin"` for a separate experimental build. Omit both trace options for ordinary code. This is an offline compilation choice. No trace is read during gameplay.

Add `--graph-edge-accounting` to `--graph-trace` to experiment with moving
instruction and block counter updates to graph edges. This offline option
defaults off and works with either stack policy and deferred flags. Rebuild
the private header and retrain its matching profile. Execution still
requires the native experiment. Keep the selection trace fixed.

The generator computes independent minimum instruction and block counts
from all external roots to each node. A transfer updates only the differences
between these minima and the path just taken. Every node retains its exact
budget check and cancellation poll. Proof failures, short budgets, faults
and exits reconstruct the counts at the original boundary. Graphs without
bounded, reachable nodes retain the original accounting. The compiler may
already simplify counter updates, so judge the result on linked code and
paired gameplay timings.

Add `--graph-lazy-flags` to `--graph-trace` for an experimental private
header. This works with either stack policy. It changes only graph bodies.
An adjacent conditional branch can compare masked integer operands or test
a result directly when at least one local successor overwrites all arithmetic
flags before using them. Supported producers are CMP, TEST, ADD, SUB, AND,
OR and XOR. Unsupported conditions, partial writes and unknown instructions
keep the ordinary flag calculation.

The graph captures operands before updating an aliased destination. It
reconstructs flags on the other branch if needed and on a budget cut,
cancellation, failed stack proof or instruction fault up to and including
the overwrite. Mixed joins distinguish the incoming calculation from an
ordinary entry. A successful overwrite discards it. Keep the trace and
profile fixed when comparing headers. Block entries alone cannot establish
that an overwrite succeeded or that the experiment reduced CPU time.

Use `--graph-flag-flow` with `--graph-trace` to extend the experiment
within a block and across multiple verified transfers. This option includes
the adjacent branch optimization. It can also run with the existing
`--graph-lazy-flags` switch. Omitting it preserves the original policy.

The generator first finds paths to a complete overwrite without a flag
observer. It then propagates the possible incoming calculations over every
legal edge. A mixed join keeps a tag until the next overwrite. Direct calls
and returns may carry a calculation through the checked path. The actual
stack word and target are still checked. A different destination, refusal
or stop recovers the precise preceding state. Partial writes such as INC,
carry consumers such as ADC and ADCX, and unrecognized helpers require concrete flags.
Alternate roots start with concrete flags even when a backedge can bring a
deferred value to the same block. The synthetic graph tests cover both
the original and extended policies with and without edge accounting.

### State transfer across verified edges

Add `--graph-state-transfer` to `--graph-trace PATH --graph-offsets` for
an experimental private header. This includes flag flow. The default
generator and public entry signatures stay unchanged. For a matched
comparison, use identical profile, trace, startup, fixed page and accounting
settings. Omit only the transfer switch from the control. The compiler switch adds no environment variables.

The generator propagates uses backward through verified successors.
Each entry also needs every register that a predecessor may have changed,
even if the next instruction overwrites it. A missing predecessor value
comes from the backing bank on that edge. The recovery mask includes only
possible earlier writes and the completed prefix of this block. Budget
cuts, failed checks and cancellation publish the exact preceding state.
The generated code never drops a guest memory operation or predicts a
return without reading the return slot.

A conditional branch can read a deferred calculation when all incoming
paths supply the same operation and width. For example, an unsigned carry
branch after a 32-bit addition compares the wrapped result with the first
masked operand. External entrances and conflicting flag recipes require
concrete flags at the branch. A pending scalar VEX load can cross a
disjoint XMM register copy. A helper that may observe those lanes first
receives the complete value, including the cleared upper half.

State transfer uses only the existing selected graphs. It adds no entry
points or additional hot pairs. Combine it with `--graph-frame-offsets`
and `--graph-data-offsets` to test recovery through failed grants.
Use `cpu.native_graph`, `cpu.native_moves` and
`cpu.native_integer` for the synthetic cut and recovery checks.

For an offline coverage estimate, add `--graph-offsets --graph-prefix-study 128`
and optionally one or more `--graph-prefix-replay "$PRIVATE/test.bin"` arguments.
The study selects up to 512 copies of blocks along common paths through existing
graphs. Only the original training trace affects selection. A dispatch boundary,
unknown block or missing graph edge ends a path. The normal generated header
is unchanged. No prefix runs in the application.

The `ARM_GRAPH_PREFIX` JSON line contains aggregate counts for training and then
each replay in argument order. Starts count graph entries with a selected root.
Visits count matched block entries and steps sum their decoded lengths.
Continuations count paths that leave a selected prefix while remaining in the
same graph. The study never restarts a prefix inside that graph invocation.
Traces record entry attempts. Budget, cancellation, memory checks and actual
return targets still govern execution. Counts cannot establish time saved.

The planner merges adjacent blocks by observed edge count into at most 12 disjoint graphs, each with up to 64 blocks and eight external entries. It retains edges seen at least twice. It validates block bytes, instruction boundaries, direct edges and up to four possible continuations per return against the decoded inventory. Each return still reads and compares the current guest stack word. Unknown destinations use the ordinary executable check. The planner never links an indirect call or jump.

Each graph keeps scalar state local across joins and loops. Ordinary paths handle short budgets and any entry whose address range could contain the stop or service. Each block checks cancellation. An exit publishes the precise PC, flags, register bank and remaining budget. By default, stack operands retain ordinary per-block checks. For a separate comparison add `--graph-stack-ranges` at generation time. With this option, operands can share a checked host range only where all incoming paths agree on the displacement from an entry register. Conflicting facts become unknown. Every guest store remains observable through aliases, and failure to acquire a range declines the graph before its first instruction.

`ARM_REGIONS` reports live graph entries, block attempts and instruction charges when using this mode. An increase in those counts does not imply a reduction in frame time. Compare a counters-only gameplay launch to both the FEX control and the linear region build. Keep the independent reference and the same workload for all runs.

### Carrying checked stack ranges along edges

Use `--graph-offsets` with `--graph-trace` to test the edge-based stack policy. This is an alternative to `--graph-stack-ranges`. The resulting private program runs under the existing ARM experiment only.

The compiler determines how each block changes RSP. It tries the most frequent internal edges first and groups compatible blocks whose stack accesses fit in one interval of up to 1,024 bytes. The trace supplies ordering only. For each edge into a block that needs a pointer, generated code can carry that pointer only if the source has the same checked interval and its proven stack adjustment reproduces the destination offset. A partial write, unknown change or inconsistent loop depth can require a new check. Each external entry starts from the current RSP. Frame-pointer accesses require a proven derivation from that block’s incoming RSP. Branches never carry a captured guest value in place of a memory read.

A check obtains one writable, non-executable host allocation through the normal permission and GPU-fence checks. If it fails, execution publishes the already completed prefix and resumes ordinary code at the destination without recording a second entry. Budget, cancellation, target and service guards remain in force. Every store remains visible to subsequent accesses, including reads of aliased return words.

For diagnostics only, compile the CPU adapter with `PS5_ARM_OFFSET_STATS` defined, then use detailed timing. Each `ARM_OFFSETS` row reports sequence, cumulative range probes, internal refreshes (a subset of probes), misses, edges that carried a proof, and original fused guard sites reached with a proof. Subtract endpoints over the measured frames. The last counter less probes estimates logical checks avoided in graph code. An edge can arrive at a cancelled block or a short budget. The counts do not directly measure machine instructions or time. Omit the definition for both arms of the counters-only comparison.

### Carrying a frame range

Add `--graph-frame-offsets` to `--graph-trace` and `--graph-offsets` for this offline experiment. Regenerate the private header before building the native dispatcher. The default generator keeps the original RSP policy.

Each graph may carry a second checked range for operands relative to RBP. A prologue can derive the entire frame interval from its incoming RSP grant before the next block replaces that grant. Other entries bind the live RBP through the same checked writable stack path. Compatible edges preserve the frame only when the register adjustment and the destination interval agree exactly. A join can reuse one predecessor's grant and require a fresh one on another edge.

A saved frame pointer can be overwritten through an alias. POP and memory loads still read the actual bytes. A restored RBP needs a fresh proof before subsequent blocks can use it. An unproved operand within the restoring block keeps its ordinary check. A failed frame probe resumes ordinary execution before the destination block, including any pending scalar and arithmetic flags. Read-only mappings can therefore still serve legal reads. No pointer outlives its graph invocation.

With `PS5_ARM_OFFSET_STATS`, both frame and stack probes, refreshes, misses and covered groups contribute to the existing counters. Reuses count individual proofs, including a frame derived from an RSP interval. One edge can reuse both. Run the synthetic `cpu.native_graph` and `cpu.native_graph_offsets` tests before measuring. For timing, use matching training and replay inputs and omit diagnostic counters from both builds.

### Proving ordinary data ranges

Combined generation includes frame and data offsets. Isolated generator
tests can specify `--graph-data-offsets` with `--graph-trace` and
`--graph-offsets`. Generated primary launches require data offsets enabled.

At the first eligible operand, the graph checks one interval per selected
base. Each interval covers the selected constant offsets from one stable
register definition and must fit within 1 KiB and one allocation.
Two eight-byte loads at +8 and +16 need [8, 24). A store anywhere in the
group requires a writable interval. The guest register stays unchanged
by the translation. A signed displacement that wraps, a hole, a fenced
page or a failed permission check takes the checked path. The prefix runs
once. Each subsequent access executes in guest order, so an earlier
store can commit before a later fault. Debug builds independently resolve
the pointer through the mapping table.

Proofs end at a base write, including partial and implicit writes, or at
the end of a basic block. Unproven accesses keep their existing checks.
The generated application does not probe an extra cache of writable
ranges on scalar accesses. Services, mapping changes, GPU fence
publication and ownership transfers require leaving the graph.

Run `cpu.native_graph` and `cpu.native_graph_plan` in a generated fixture
build. The independent data reference disables non-stack fusion. Under
the exclusive host benchmark lease, run `native_graph_test --benchmark-data`
in Release without memory diagnostics. This compares the original graph
and the spans-only path on repeated and alternating allocations. The median time per load
includes loop and dispatch work.

### Native data validation counts

For a separate diagnostic build, add `-DPS5_ARM_MEMORY_STATS=ON` to the evaluation configuration with the same generated native header. Rebuild the runner and repeat the same verified workload with `PS5_FEX_TIMING=0`. Collect the `ARM_MEMORY` rows and the applicable diagnostics below from stderr. The option defaults to OFF. Leave it off for timing comparisons.

Each row covers one frame since the previous report, including startup in the first row. Columns after the marker are

```
sequence charges direct_hits direct_misses stack_hits stack_misses window_hits window_misses window_failures stack_window_hits ordinary4 ordinary8 ordinary_fills ordinary_failures fills region_searches
```

* Direct operands use a previously checked block range. A direct miss rejects a width or permission mismatch. A stack grant miss probes a window. Of those probes, `stack_window_hits` hit and `stack_misses - stack_window_hits` called refill. Subtract these from the corresponding window totals to isolate other window traffic. Failed refills count toward misses.
* Fixed single-page reads check exactly four or eight bytes. Their translation hits equal `ordinary4 + ordinary8 - ordinary_fills`. Cross-page reads use windows. Failed reads count toward attempts.
* `fills` counts actual data fill calls, including failures. `region_searches` counts the subset reaching the ordered mapping table after a region cache miss. Both exclude text, service and fallback work outside native data checks.
* Compare `1000 * sum(region_searches) / sum(charges)` over frames with positive total native guest charges. Check charges against differences of cumulative `ARM_NATIVE` charges. Include zero-progress attempts. These nested counts measure validation frequency. They cannot establish a percentage of elapsed time or count every guest load and store.

With the data experiment active, the memory diagnostic also emits

```
ARM_ACCESS sequence kind accesses validations refills denials bytes
ARM_STACK_CHECKS sequence sp_single sp_grouped sp_probes bp_single bp_grouped bp_probes
ARM_PROVEN sequence attempts denials successful_payloads bytes
ARM_CHECK_NS sequence validation_ns invalidation_ns
```

See the [access inventory](arm-inventory.md) for the dynamic breakdown,
graph subsets and a per-frame reconciliation command.

Kinds reflect the generated access path. Stack includes RSP and frame
grants, fixed covers specialized constant reads, affine covers grouped
data and its checked retries, and arbitrary covers the remaining
ordinary window accesses. Payload counts and bytes include successful
accesses only. Validation counts include unsuccessful probes and checked
retries. Refills count nested calls to the mapping lookup on a miss.
A denied probe can be followed by successful individual accesses.

Regenerate the header before using `ARM_STACK_CHECKS`. The SP and BP
columns classify checks by the live RSP or RBP base, before any window
refill. Each original single operand or fused group contributes one
check. A graph range admission contributes a probe even when it fails.
An ordinary retry then counts its own checks. These six columns sum to
`stack_hits + stack_misses`. The stack row in `ARM_ACCESS` also includes
separate direct-call frame validations.

To measure frame hoisting, keep the same input and graph plan and add
only `--graph-frame-offsets` to the candidate. Use the data experiment
on both sides. For a second count, leave `PS5_FEX_TIMING` unset in the
memory diagnostic. It also enables `PS5_ARM_OFFSET_STATS`. Difference
the cumulative `ARM_OFFSETS` fields (probes, refreshes, misses, reuses,
groups) between returns. Refreshes are a subset of probes. On identical
paths without misses, the additional groups covered minus additional
probes should equal the drop in stack validations. Verify work, outputs
and terminal state before comparing them. Never time a counter build.

`ARM_PROVEN` is a subset of the affine row for the same return. It counts
attempted span checks, rejected checks and the successful accesses and
bytes through admitted spans. Individual retries after rejection do not
contribute to the last two fields. For coverage, divide the sum of
successful span accesses by the sum of accesses across the four
`ARM_ACCESS` kinds. Count each return once. To determine which checks a
span can eliminate, compare its operands with the original fused groups
and individually checked accesses. Replacing one existing fused check
with one span check saves no validation, even with many payloads.

The two intervals in `ARM_CHECK_NS` use the host uptime clock. An outer
native data query includes its nested rights, bounds, refill and fence
checks once. Invalidation covers protection, GPU fence changes, rollback
and removal after detachment. The intervals include timer overhead and
possible preemption. They omit validation in other execution engines.
Use a separate [owner CPU sample](../../experiments/live/arm_pc_sample.md)
on matching guest work. Neither diagnostic alone establishes an upper
bound on all active guest threads. Keep both out of scored runs.

`ARM_ARENA` takes snapshots at first validated offset dispatch and after
`ARM_ARENA_ACTIVITY 1` if active on the first frame. In each
round (0 first, 1 repeat) it reserves an inaccessible contiguous extent
from guest offset zero, releases it, then measures simultaneous bounded
segments, one per region. `zero_based` identifies the strategy even on
failure. Check `error` (errno), `released` against `reservations`, and
`success` before comparing reservation latency and process RSS deltas.
`holes` counts bytes within the extent. Of the occupied prospective host
pages, `partial` have holes, `mixed` have differing mapped permissions and
`split` span multiple regions. These overlap. `gpu_only_pages` uses guest
page units. No trial replaces or copies existing backing.

`ARM_ARENA_ACTIVITY` gives cumulative successful map, unmap, rollback,
protection, write fence, nonempty release and read watch update counts
for the memory owner at each reported frame. The range totals include
repeat installations. Difference successive rows for deltas. See the
[arena decision](arm-arena.md) before using these diagnostics.

### Sampling scalar transfers separately from checks

For an unscored [owner CPU sample](../../experiments/live/arm_pc_sample.md),
configure a separate build with the generated `PS5_ARM_NATIVE_HEADER`,
`-DPS5_ARM_PC_SAMPLE=ON` and `-DPS5_ARM_MEMORY_SAMPLE=ON`. The latter
defaults to OFF and requires `PS5_ARM_FIXED_PAGES`, `PS5_ARM_MEMORY_STATS`
and `PS5_ARM_WINDOW_REPLAY` to be OFF. Use independent sampling seeds
and match guest work against the counter run.

This build prevents inlining of selected checks and wraps scalar loads
and stores in `payload_load` and `payload_store`. Inspect the matching
binary to identify the actual 1-, 2-, 4- and 8-byte transfer instructions
inside those wrappers. Count their PCs as payload work. Separate calls,
width selection, spills and returns from both transfers and validation
instructions. Leave ambiguous native code in `mixed` and PCs of uncertain
scope unclassified. Vector accesses and inlined work can remain unresolved.
The extra calls and changed code layout affect execution. Samples cannot
establish the cost of removing checks from a normal build.

### Fixed RIP-relative reads

With `--graph-offsets`, a four- or eight-byte RIP-relative load by `MOV`, `VMOVSS` or `VMOVSD` can use the existing guest page translation cache when the entire operand fits in one 4 KiB page below 2⁴⁷. Only the address is constant. Each guest read checks the translation and reads the current bytes, including changes from earlier aliased stores. A cache miss checks the full range, read permission, executable exclusion and GPU fences. A denied read exits at the original instruction. Cross-page loads and stores retain their existing checks.

For an experimental alternative, regenerate the private header with
`--graph-offsets` and configure a separate build with
`-DPS5_ARM_FIXED_PAGES=ON`. New single combined builds already enable this option. The compiler
ranks up to eight pages across all graphs by estimated read frequency.
The trace influences selection only. Check that the generated
`fixed_read_pages` array is nonempty before comparing runs. An empty
array is valid for a program with no eligible operands and leaves the
ordinary checks in place. Each dispatch starts with eight
empty slots on the host stack. The first read on a selected page checks
the entire guest page for ordinary readable backing. Failure declines
at that instruction. Later reads use the same host allocation and still
load the current bytes at their original width. No slot survives a dispatch
or service. Protection, detach and GPU fence updates require a paused
engine. Every unselected or crossing read keeps its original path.

This mode needs memory statistics and window replay disabled. With
`PS5_ARM_NATIVE_FIXTURE=ON`, build `native_fixed_pages_test` and
`native_graph_test` and run
`ctest -R '^cpu\.native_(fixed_pages|graph|graph_plan)$'`.
Compare independently trained releases and include page setup and
transition costs in gameplay measurements. Short dispatches may regress.

For #1097, regenerate with `--arm-runtime`. The graph table keeps its
original slots. Fill spare slots, up to eight pages total, by training
edge frequency outside graphs. By default the admitted owner also
uses these slots for ordinary RIP-relative
`MOV`, `VMOVSS` and `VMOVSD` reads of four or eight bytes. An unsuccessful
admission retries the original checked operand. The slot grants read
access only. A writable allocation can be borrowed because every load
rereads its backing and the owner cannot change mappings or publish
GPU writes during a dispatch. No host addresses are generated offline.
Set `PS5_EXPERIMENT_ARM_DIRECT_MEMORY=0` before launch to disable both
the direct memory arena and these extra ordinary reads.

Use a separate `PS5_ARM_MEMORY_STATS=ON` build with
`PS5_ARM_FIXED_PAGES=OFF` to count the new ordinary accesses. Graph
reads retain their diagnostic translation path, so this measures
ordinary admissions without borrowing preexisting graph grants.
`ARM_FIXED sequence validations denials accesses bytes` is a subset of
the fixed row. Successful accesses also contribute to direct hits.
Include its validations in the translation denominator alongside
ordinary4 and ordinary8. The checked retry appears in arbitrary.

### Scalar carry and memory shifts

Register ADCX and ADOX read both inputs before replacing the destination.
ADCX consumes and updates CF. ADOX uses OF as an independent unsigned carry.
Dword writes clear the upper dword. The checked frontend handles both
instructions on an invalid-instruction retry. Guest CPUID responses are unchanged.

Memory shifts require read and write access to the full operand even when
the masked count is zero. The D0 and D1 encodings supply a count of one
without an immediate byte. The decoder can label that count with the
operand width, including `imm64` for a qword shift.

### Locked updates and cache hints

`LOCK INC` and `LOCK DEC` request writable memory for exactly the operand
width, including a single byte at the end of a page. They preserve carry
and compute the other arithmetic flags from the value returned by the
atomic update. `LOCK OR` uses the same ordered fetch operation and leaves
the auxiliary carry flag undefined. If the writable range is unavailable
or a wider atomic operand is misaligned, the instruction stays pending
for checked execution with its guest state unchanged.

Locked BTS and BTR use the previous bit from the atomic update for CF.
A signed register index can select a different dword on either side of
the nominal address. The compiler checks the adjusted word at execution
time. An immediate index selects a bit within the nominal word.

Prefetch hints consume one instruction of guest credit without accessing
memory, even when their indexed target is unmapped. CLZERO checks the
entire aligned 64-byte line containing RAX (EAX with the address-size
override) before clearing it. CLFLUSH and CLWB check read permission on
the addressed byte and order memory operations. Serialized guest RAM has
no separate data cache or persistent storage to write back.

### Loading vector operands

The native VEX.128 moves clear the upper half of the destination YMM register, even for a register self-copy. A checked memory load reads exactly the operand width for both plain and indexed addresses. Scalar `VMOVSS` and `VMOVSD` loads zero the rest of XMM. `VMOVDDUP` duplicates one eight-byte input across XMM. A failed load leaves both halves untouched. Stores leave their source registers intact.

Generated graphs collect the modified-register bits for loads in a local mask. All exits, including fault and short-budget paths, merge that mask with any changes made by arithmetic helpers before the dispatcher or an ordinary block resumes. Helpers in a graph may add bits, but cannot consume or clear the mask while it is incomplete. Ordinary blocks update the mask directly.

Regenerate private headers with the current `tools/arm_native.py` and the original generation options before rebuilding the training and scoring releases. Old generated `VANDNPS` bodies can read the destination in place of the first encoded source. Recompiling those headers alone cannot recover the missing operand. The compiler rejects the old `fp::load<0, 0>` form with a regeneration message.

With `--graph-offsets`, the compiler can keep up to two scalar XMM values in graph locals. It ranks registers by the frequency of stores that can forward a value and loads that supersede it. The second register must have at least one load that can skip a previous bank write. Only checked narrow moves qualify. A trace can influence ranking. The compiler establishes safety separately over the entire graph.

Each external entry starts with no pending values. A block inherits a register only if every incoming path supplies it. Values and load widths may differ. A failed load preserves the previous value. All guest reads and writes keep their original order, widths and permissions. An edge publishes each value the destination cannot inherit. A vector helper publishes the registers it may observe or change, including both pending values if its effects are unknown. Every exit publishes all remaining values, including failed stack checks, ordinary execution on a short budget and cancellation.

For a synthetic comparison, build `native_graph_test` in Release without memory diagnostics, using the same test sources for both generators. Under the exclusive benchmark lease, alternate the ready binaries in both orders with `--benchmark-scalars`. Each invocation checks the single-stream, interleaved and legacy-reader loops against checked execution, warms each graph once and reports guest steps and elapsed nanoseconds for the next run.

### AVX arithmetic and conversion

Regenerate native headers with the current `tools/arm_native.py` when updating
the backend. Scalar and packed FMA3 snapshot all three inputs and share the
132, 213 and 231 operand ordering. Scalar results preserve the other XMM
lanes of the old destination. VEX.128 results clear the high YMM bank.
When the MXCSR precision flag is already set and all active inputs pass
the exponent checks, the compiler can emit packed ARM64 fused instructions.
Otherwise the shared lane helper computes the result and exception flags.
VFMADDSUB subtracts the addend in even lanes and adds it in odd lanes.
VFMSUBADD reverses that pattern. Both keep one rounding per lane.

Packed floating-point equality, less-than, less-than-or-equal and extrema
use vector comparisons when every active input is zero, normal or infinite.
MIN and MAX select the second input on ties, preserving its sign of zero.
Any NaN or subnormal routes the operation through the shared lane helper
for NaN payloads, denormal handling and MXCSR flags.

`VDPPS` reads the whole memory operand even when the product mask is zero.
It rounds each enabled product and each pairwise sum separately. The low
mask selects output lanes after the arithmetic. The ARM64 fast paths for
dot products and packed double multiply and divide check the exponent range
and require an already sticky precision flag. Other inputs use the checked
lane arithmetic. A failed memory check or unsupported MXCSR mode leaves
the instruction pending with its inputs and status intact.

Scoped execution enables the XMM register square-root corrections and
the memory form of `VCVTDQ2PS`. VEX scalar memory conversions, rounding,
roots and reciprocal estimates read only the selected element. They merge
the rest of XMM from the first source and clear the high YMM bank.
F16C memory operands use 8 bytes for four halves or 16 bytes for eight.
Run `cpu.native_differential` for arithmetic and conversion edge cases and
`cpu.native_extended` for dispatcher exits and memory boundaries.

### Packed integer and VEX.128 instructions

Packed integer widening reads only the source bytes consumed by the selected lane sizes. A shared shift count uses the low 64 bits of an XMM register or a checked 16-byte memory operand. Per-lane shifts use the full unsigned count of each lane, including counts greater than the lane width. Regenerate manually supplied private headers with the current compiler to pick up the shared widening, shift and VEX.128 helpers.

The checked CPU model supplies AES and PCLMULQDQ in CPUID leaf 1. The emulator provides VEX execution through split AVX banks independently of the checked CPU's AVX bit. The differential test checks the two family bits against the pinned CPU and compares individual operations with legacy XMM instructions. Guest CPUID responses are unchanged.

Guest CPUID leaf 7, subleaf 0 has EBX bit 29 clear. The checked CPU raises
an invalid-instruction exception for SHA256RNDS2, SHA256MSG1 and SHA256MSG2.
These three forms remain checked exits at their original instruction pointers.
The differential fixture verifies the feature bit, exception and unchanged
destination.

VAESENC and VAESENCLAST read both explicit inputs, including register aliases.
Memory VAESDEC, VAESDECLAST and VAESIMC read a checked 16-byte operand.
Register VAESKEYGENASSIST and register or memory VPCLMULQDQ consume one
immediate byte. All publish one XMM result and clear the upper half after
successful input checks.

For register VAESDEC and VAESDECLAST the checked frontend delegates to a two-operand implementation that reads the old destination and preserves the upper half. The native compiler requires the first source to equal the destination and the upper destination to be zero. A failed guard or unavailable host feature leaves guest state unchanged. Each accepted instruction still costs one guest charge.

### Legacy SSE and MMX

Legacy SSE reads the old destination for destructive operations and preserves the high YMM half on every XMM write. A graph publishes any pending scalar before a legacy helper can read or replace it. Packed arithmetic, MOVAPS and MOVDQA require aligned memory in the native path. MOVUPS, MOVDQU and the narrow transfers use their exact operand widths without an alignment requirement. A failed grant or alignment check returns to the checked engine at the instruction.

The immediate EXTRQ correction selects the destination in ModRM.r/m. The INSERTQ correction reads both explicitly encoded registers. It keeps the unused high qword and ignores the upper two bits of each selector. Undefined bit ranges stay with the checked engine. The correction does not change CPUID. Scalar conversions use the supplied guest rounding mode. The dispatcher can withhold MXCSR when the floating-point environment is unavailable, and arithmetic outside the supported mode stays checked.

MMX borrows the physical x87 registers through a dispatch-local X87Bank. Its first use imports the checked thread's ten-byte FP registers, status and tags after any memory grant. The register index is independent of TOP. The adapter matches the checked engine's low-64-bit writes and retains the two remaining bytes. MMX entry resets TOP and marks all slots nonempty. The checked PMADDUBSW helper leaves TOP and tags alone, so that form requires an already active MMX state for native execution.

Every native exit publishes the modified physical slots and stack metadata before a checked instruction, service or thread switch. The next entry imports again on demand, including after EMMS or an x87 operation. The existing session bank and checkpoint layout are unchanged. Missing state and pending unmasked x87 exceptions stay checked. The synthetic cpu.native_mmx fixture compares both engines over register aliases, page boundaries, partial retirement and checked EMMS / FLD1 transitions.

### x87 and floating-point state

The checked frontend and generated ARM64 blocks share the MMX register bank. Each x87 slot stores an explicit 64-bit significand and a 16-bit sign and exponent field. TOP maps logical stack positions to physical slots. Integer arithmetic keeps the full extended precision until the guest precision and rounding controls apply. A waiting instruction with an unmasked exception returns to the checked engine at its original PC. FNCLEX can clear the exception and EMMS empties the tags while preserving the register bits.

FLDENV and FNSTENV use a 28-byte environment. FXSAVE and FXRSTOR require a 16-byte aligned, accessible 512-byte area even when the decoder labels the operand as eight bytes. The compiler keeps these checks separate from combined memory grants and publishes pending XMM values before either operation. FXSAVE preserves bytes 416 through 511. FXRSTOR validates MXCSR before changing state and preserves the upper YMM halves.

Run `cpu.native_x87_state` for the synthetic encodings, rounding and exception cases, split-page faults and transfers between checked and generated code. The fixture also checks ordinary operands against Unicorn and verifies the save layout independently.

### Per-frame runtime checks

Check an experimental ARM run with Python 3.10 or later. Supply the expected
last frame from the launch and the inclusive first frame of the gameplay
window. The tool reads the complete private stderr log from frame one.

```sh
python3 -IB tools/arm_runtime_criteria.py "$PRIVATE/stderr.log" --first "$FIRST" --last "$LAST"
```

The checker reports the share of FEX entries among ARM entries plus FEX
calls, by differencing cumulative counts. Every frame including startup
must be strictly below 1%. A zero denominator leaves that claim unverified.
The window summary also reports the worst individual frame. An aggregate
ratio alone cannot establish the per-frame limit.

The initial compilation check adds preparation wall time to first-frame
compile time and subtracts the overlapping warm compilation once. The
threshold is strictly below 70 ms. Later per-frame compile totals must be
at most 16 ms. These checks exclude offline generation and application
startup unrelated to runtime compilation. Detailed deadline counters and
the shutdown report are required for a clean pass. A counters-only log
leaves internal deadline coverage unknown.

Exit codes are 0 for a pass, 1 for a measured failure and 2 for unverified
evidence. Validate the signed build, inputs, frame identities, terminal
state and rendered outputs separately. The tool does not qualify timings.

## Synthetic verification

Configure a separate testing build with `-DPS5_ARM_NATIVE_FIXTURE=ON` and no private header. Build with the same checked dependencies and a Python interpreter that provides Capstone. Run the synthetic checks with the following command.

```sh
ctest --test-dir "$TEST_BUILD" --output-on-failure -R '^cpu\.(arm_native|arm_warm|native_.*)$'
```

The fixtures exercise checked versus generated state, both halves of vector registers, flags, memory, invalidation, returns, exact budget cuts, GPU fences, worker lifecycle, and cold plans. A second check compares the full replay, terminal state and sparse images against the independent reference. Agreement on one title does not establish general compatibility or the requested performance targets.

## Source collector timing

Build with a generated ARM header or fixture and enable both
`PS5_SOURCE_SMEM_COLLECTOR` and `PS5_ARM_CAPTURE_COSTS`. In a detailed
native launch set `PS5_EXPERIMENT_ARM_CAPTURE_COSTS=1`. All switches are
off by default. Each successful collection emits one `ARM_CAPTURE_COSTS`
row with the submission sequence. Disabled and counters-only runs emit none.

The eight stage times partition collection from authority checks through
final snapshot verification. They include any nested validation and matching.
Initial probe allocation, final reporting and destruction are outside the
stage timer. The outer descriptor timer includes that overhead.

* `checks` counts successful range validations. `comparisons` counts pairs
  examined for overlap. `ranges` includes all nonempty buffers.
* `generated` counts generated-draw validations. These always retain their
  separate alias checks and never qualify for repeat matching.
* `repeats` counts successful disjoint validations whose command, vertex,
  fragment and ordered resource addresses and sizes match an earlier
  validation within this synchronous collection. The probe remembers at
  most 16 layouts. `overflow` counts unmatched layouts it could not retain.
* `repeated_ns` is a subset of `validation_ns`. `matching_ns` measures the
  extra comparison and recording work. For command reduction alone subtract
  `reduction_checks_ns` and `reduction_match_ns` from `reduction_ns`.

A layout match establishes no equality of resource data, permissions,
shader inputs or command results. Every validation and payload read still
runs. Report coverage separately from time and measure final frame
performance without instrumentation.

## Paused input refresh diagnostic

Build with `PS5_SOURCE_SMEM_COLLECTOR=ON`, a generated ARM header or fixture,
and `PS5_ARM_CAPTURE_REFRESH=ON`. In a detailed native run with live CPU
timing, set `PS5_EXPERIMENT_ARM_CAPTURE_REFRESH=counts` for request counts
or `=1` for counts and timing. Both switches default off. Compare with an
unset run of the same binary. Use an uninstrumented build for performance.

A dynamic capture reaching its end emits `ARM_CAPTURE_REFRESH`. Match
`frame` to the live submission sequence and reject missing rows for the
chosen dynamic window. Mask bits 0 through 4 record geometry, first draw,
descriptor collection, sampled backings and draw inputs. Their combined
`scope_ns` excludes provenance, metadata and reporting. All times are
zero in counts mode. Verify equal masks and request counts between runs.

* `read_ns` includes checked guest reads, validation and data transfer.
  `requested` counts requested bytes including repeated and refused reads.
* `visibility_ns` and `ownership_ns` cover GPU mapping checks and direct
  memory ownership queries. Nested operations count once at the outer level.
* `storage_ns` covers explicit staging buffer creation and resizing for
  current inputs. It excludes general container copies and deallocation.

Subtract the three access times from `scope_ns` to estimate optimistic
headroom for a recipe preserving those operations. Subtract storage too
if the recipe retains these allocations. The remainder still includes
required alias checks, comparisons, unmeasured work and instrumentation.
A cache would also incur verification and miss costs. This diagnostic
cannot establish a speedup or authorize reuse of any previous inputs.

## Draw production diagnostic

Set `PS5_EXPERIMENT_DRAW_TIMELINE=1` only for a diagnostic live launch. A
`DRAW_TIMELINE` line records each captured submission in steady-clock
nanoseconds. Match its sequence to an accepted `RT_FRAME` from the same run.
The command snapshot can precede a later resource or rendering failure.

`activation_ns` marks the captured baseline. Each pair in `production_ns` and
`commit_ns` brackets one dynamic automatic draw from entry to checked return
and packet validation. `handoff_ns` precedes the submission callback and
`capture_begin_ns` follows any required GPU drain. Use positional matching
only on complete rows. An existing baseline draw, invalid generation,
uncertain packet boundary, missing or altered draw, or more than 4,096
draws prevents complete coverage. A baseline may already contain work.

The gap between first draw entry and capture is an optimistic opportunity
for a design that needs that draw. It says nothing about input stability,
the readiness of earlier fills, or permission to render or publish.
Recording adds work during capture. Leave it disabled for scored runs.

### Host time with overlapping Metal execution

For a headless Metal diagnostic, add `PS5_EXPERIMENT_ARM_HOST_TIMING=1`
to both the FEX and native launches. Use the same frame lag, workload and
sampling settings. Keep the complete stderr log private. Each `RT_FRAME`
now has a separate `ARM_GPU_SPANS` record. Use the expected final sequence
from the launch and the first frame of the measurement window.

```sh
python3 -IB tools/arm_host_time.py "$PRIVATE/stderr.log" --first "$FIRST" --last "$LAST" --rows
```

The checker reads from frame one, including the predecessor of the chosen
window. It requires paired ordered markers and a drained final frame. It
rejects missing or invalid clocks and recomputes the exclusion from the
recorded spans. Validate inputs, guest state and outputs separately.

* `cpu` is the runtime engine timer, including native entry, handback and
  fallback. Outer service dispatch and publication are in the host interval.
* `return_wall` runs from the previous checked guest return to this one.
  `host` subtracts only verified device execution during a blocked wait.
  A deferred publication charges that wait to the next return. The final
  synchronous drain can include both the pending and current submissions.
* `completion_wall` runs between successive completions, each the later of
  retirement and guest return. `spacing` subtracts the current publication's
  exclusion from that interval. Use it to cross-check throughput.

The diagnostic reads [Metal GPU timestamps](https://developer.apple.com/documentation/metal/mtlcommandbuffer/gpustarttime)
after completion. It brackets system uptime with monotonic samples before
and after replay. Each span is shortened at both ends by the clock uncertainty.
Only the union within the interval after both the host join and final commit
return, ending at worker completion, is excluded. Encoding, commits, gaps
between buffers, concurrent CPU work, readback and publication remain charged.
Invalid calibration gives zero credit and invalidates the measurement. Keep
the unadjusted intervals to assess instrumentation overhead.

### Sharing draw inputs with a deferred renderer

Set `PS5_EXPERIMENT_ARM_SHARE_INPUTS=1` to freeze the current draw recording
after successful live capture. This opt-in requires native execution,
optimized live capture and draw recording. With frame lag enabled, the
renderer can keep the same immutable sampled backings, initial attachments
and enriched submission when it copies the result. The original submission
still has its own storage. Each frame reads and validates fresh guest data.
The worker holds no guest pointers. Cancellation and clearing the owner's
result leave the worker's snapshot alive. A synchronous submission can pay
the freeze cost without avoiding a copy.

The outer timing diagnostic below prints one `ARM_DRAW_SNAPSHOTS` line at
teardown when the renderer received deferred requests. `deferred` counts
enqueued snapshots, including work cancelled after enqueue. `shared` counts
identical draw-recording objects on both sides of the handoff. `bytes` and
`shared_bytes` count their respective image, attachment and enriched buffer
payloads. Both exclude allocation overhead and the original submission.
These counters measure CPU copies avoided. Guest publication, GPU execution,
release labels and readback accounting stay unchanged.

```sh
cmake --build "$build" --target draw_snapshot_test
ctest --test-dir "$build" -R '^runtime\.draw_snapshot$' --output-on-failure
python3 -B tools/bench_peer.py --wait 300 -- "$build/draw_snapshot_test" --bench
```

The optional synthetic CSV alternates ABBA and BAAB order. `clone_ns` covers
freezing when enabled and the result copy. `roundtrip_ns` includes that
interval, counting, worker byte comparisons, both releases and acknowledgement.
Use matched lagged gameplay runs to assess the total effect on frame time.

### Outer dispatch and service timing

For an unscored headless native diagnostic, add `-DPS5_ARM_OUTER_CLOCK=ON`
to a separate checked FEX build with a native program and tests enabled.
Use the same signed live launch and `PS5_EXPERIMENT_ARM_HOST_TIMING=1` as
above. The option defaults off. It adds no clocks to the default build.

```sh
cmake --build "$build" --target arm_outer_clock_test ps5_live
ctest --test-dir "$build" -R '^runtime\.arm_outer_clock(_report)?$' --output-on-failure
python3 -IB tools/arm_outer_clock.py "$PRIVATE/stderr.log" --first "$FIRST" --last "$LAST" --rows
```

Each `ARM_OUTER` record partitions owner-thread wall time from `resume_ns`
through the current checked submission return. Only the innermost active
scope accrues time. The checker validates the entire drained sequence,
including dispatch counts and the verified GPU exclusion, before selecting
the requested window.

* `engine` reuses the quantum timestamps. `dispatch` measures the rest of
  `Session::dispatch`, including scheduling, budget retries and exit checks.
  `calls + retries == quanta`. The older `RT_FRAME` engine and dispatch
  counters end before capture and its checked return. They can also include
  publication inside an engine call.
* `handler` measures constructor, platform and dynamic import callback bodies,
  including their internal checks. The outer service guards, result handling,
  post-return checks and unclassified work remain in `other`. Frame one has
  a separate `prefix` for startup before the live session clock began.
* `capture` covers submission capture and handoff. `publication` covers
  completion checks, guest writes and observers, even during an engine or
  service callback. `wait` measures the nested renderer join. `wait_host`
  subtracts the same verified device credit as `host`, exactly once.
  Concurrent worker execution adds no separate charge.

For the guest CPU runtime excluding service bodies and graphics work,
`cpu_lower` sums engine and dispatch. `cpu_upper` also includes every
unclassified interval and startup prefix. `cpu_with_handlers` adds the
measured handler bodies. Adding capture, publication and `wait_host` to that
last figure reproduces `host`. These are elapsed-time bounds for the measured
paths. They include descheduling and instrumentation. Service work remains
required. The threshold counts describe this diagnostic only. Per-dispatch
and per-handler clock reads and logging affect the result. Repeat performance
measurements with the option off.

To measure the upper CPU bound with fewer clock reads, use the same native
host timing build with `PS5_FEX_TIMING=0` and
`PS5_EXPERIMENT_ARM_OUTER_UPPER=1`. Leave both the boundary option and
`PS5_SERVICE_PROFILE` off. Detailed service timing and boundary timing
require per-quantum timestamps. Legacy service profiling adds per-call
clocks. All three conflict with this mode. Select the matching checker explicitly.

```sh
python3 -IB tools/arm_outer_clock.py "$PRIVATE/stderr.log" --first "$FIRST" --last "$LAST" --rows --upper-only
```

`ARM_UPPER` counts dispatches, quanta, retries and checked requests without
clocking each dispatch or quantum. The timer still separates handler bodies,
capture, publication and wait. Everything else from session start, including
dispatch and transitions, stays in `runtime_ns`. Adding the launch prefix
gives `cpu_upper_ns`. The same return boundaries, final drain and verified
device deduction apply. `RT_FRAME` marks `cpu_timing` as `upper_only` and
omits `unicorn_us`. There is no lower estimate in this mode. Use the ordinary
mode for tooling that requires per-quantum time. Compare both modes on the
same signed executable before attributing a timing difference to profiling.

To subdivide `dispatch` and `other`, leave the upper-only option off. Set
`PS5_EXPERIMENT_ARM_OUTER_BOUNDARIES=1` and pass `--boundaries` to the
checker. This reuses the same timestamps and requires an `ARM_BOUNDARIES`
row per frame. Start the log at launch and run through the terminal drain.
The checker verifies both partitions on every frame before filtering.

* Dispatch entry ends at the first engine quantum. Exit begins after the
  last quantum. The `ret_` fields cover dispatches requesting a checked
  service return, including refusals. `retry` covers gaps between quanta.
* `to_scalar`, `to_dynamic` and `to_handler` span dispatch exit to scalar,
  dynamic and remaining callback entries respectively. `from_handler` spans
  callback exit to dispatch entry. `resume_gap` spans a checked request's
  dispatch exit to the next dispatch. Only adjacent boundaries qualify.
  Interrupted and unmatched intervals remain in the respective `rest` fields.
* `fast` counts actual checked returns and must agree with `RT_FRAME`.
  `fast_ns` is a subset of `engine_ns` excluding nested publications.
  Never add it to engine time. None of these intervals establishes how much
  work can safely be removed. The diagnostic adds bookkeeping and logging.

### Sampled non-stack window replay

Use a separate Release evaluation directory with the usual checked FEX and
native header settings. Add `-DPS5_ARM_WINDOW_REPLAY=ON -DPS5_ARM_MEMORY_STATS=OFF
-DBUILD_TESTING=ON`. The synthetic test also works with
`-DPS5_ARM_NATIVE_FIXTURE=ON` in place of a private header.

```sh
cmake --build "$build" --target native_window_replay_test native_memory_test native_memory_stats_test
ctest --test-dir "$build" -R '^cpu\.native_(window_replay|memory|memory_stats)$' --output-on-failure
```

Rebuild the signed runner and repeat the same verified workload twice with
`PS5_FEX_TIMING=0 PS5_ARM_WINDOW_REPLAY=1`.
Without the last switch the dispatcher allocates no replay buffer. Keep only
the aggregate `ARM_WINDOW` lines for this analysis. Check frame counts,
native charges, fallback and output hashes against the reference separately.
Discard runs with route drift or rejected hits.

```text
ARM_WINDOW frame dispatches sampled stack fixed direct misses denied hits short_hits rejected batches measured operations checked_ns control_ns
```

The dispatcher samples validated calls with a fixed xorshift32 stream
(approximately 1 in 128). All operand counts refer to sampled calls.
Stack, fixed (including fallback) and direct attempts are excluded. Denials
are a subset of ordinary window misses. Hits stay in order in a private
512-record buffer cleared before any possible window refill and at dispatch
exit. Short batches below 64 hits are excluded. Check
`hits = short_hits + rejected + measured` and `operations = 64 * measured`.
Report coverage and skip intervals with zero operations.

Each batch checks pointer equality individually before timing. Two rounds
per mode each repeat the batch 32 times in alternating ABBA/BAAB order.
Both kernels load the same records and sum returned pointers. Only the
checked kernel selects a slot and applies the original epoch, rights, width,
extent and host offset calculation. A mismatch or invalid thread CPU clock
interval rejects the entire batch. No payload is accessed in replay.

For each run, divide summed checked and control thread nanoseconds and their
signed difference by summed operations per mode. Report all three with
the sampled and excluded counts. Repeated warm records, runtime widths and
modes, and selection for long hit sequences differ from compiled gameplay.
This measures lookup work in replay only. It cannot establish application
speedup or whether total memory handling fits a 2% CPU budget.
