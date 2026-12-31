# Static compilation after selection

Build a macOS arm64 Release tree with Unix Makefiles, patched FEX,
Unicorn, Python with Capstone, BUILD_TESTING, PS5_CPU, PS5_FEXCORE,
PS5_FEX_CHECKED_IR and PS5_ARM_STATIC_LAUNCH enabled. Disable PS5_CPU_AUTO_PGO.
Keep the build tree and compiler installed. This is a developer build.

```sh
cmake --build "$BUILD" --target ps5_ui ps5_live ps5_native_text
python3 -B tools/arm_prebuild.py --build-dir "$BUILD" --source "$GAME" --launch --auto
```

For the picker set PS5_EXPERIMENT_ARM_STATIC=1 before launching the UI.
The helper prepares one selected image and replaces itself with a signed
worker. Omitting --launch prepares and prints the worker path. The private
.arm-static directory under the build holds signed workers and metadata.
The helper compiles the owner tables and dispatcher alongside two to 24
ordinary units per image. Adjacent blocks stay together and each graph
keeps its entry wrappers. A separate unit per image shares compiled
instruction bodies for short budgets, interior entries and acyclic prefixes
outside the graph plans. The generator keeps specialized blocks for graph
nodes, cycles and their direct successors. This uses only static edges.

The shared path resolves an exact instruction start with two bit masks
and a final PC comparison. Each immutable record names a compiled body,
its literal arguments and the remaining guarded byte span. The usual stop,
service, cancellation and access checks still apply. Direct edges and
verified return hints use linked block pointers. No compilation happens
on a short slice. All units use the same Machine, calling convention,
fixed-page plan and CMake flags. The single-header generator
remains available for offline comparisons and trained builds. The remaining
objects and link command come from the local build. Treat that build, its cache and
the compiler as trusted. A warm hit still extracts and checks the image,
verifies the signature and requires runtime admission. Indirect targets
outside the discovered graph may incur checked fallback.

## Instruction coverage

The generator's `ARM_STATIC` record counts distinct instruction starts in
each image. Reconcile `decoded` by adding `lowered`, `unsupported` and the
individual checked exit counts. The record always includes `cpuid` and
`ud2`. It includes `int`, `int3`, `hlt`, `xgetbv`, `monitorx` and `mwaitx`
when present.
`lowered` means a native body exists. Memory permissions, alignment, CPU
features and floating-point controls can still require checked execution.
Use the runtime counters below to measure actual fallback.

The checked guest CPU model answers CPUID and XGETBV and controls MONITORX
and MWAITX. UD2 faults at its own RIP. The checked engine distinguishes
the single-byte INT3 service from INT with an immediate vector, including
vector 3. It also handles HLT and the resulting resume PC. All these sites
stay outside generated spans.

Locked memory updates require a complete writable RAM grant and natural
alignment of both guest and host addresses, including 16 bytes for
CMPXCHG16B. A comparison mismatch still orders memory. Repeated MOVSQ,
STOSB/Q and CMPSB/Q return to the dispatcher after each element. A denied
element leaves its pointers and remaining count unchanged for retry. A zero
count advances RIP without probing memory.

### Audit one executable offline

With Python 3.10 or newer, Capstone 5 and a matching `ps5_native_text`
build, run this command from the checkout on a readable ELF or SELF.

```sh
python3 -B tools/analyze_eboot.py /path/to/eboot.bin \
  --extractor "$BUILD/ps5_native_text" --out reports/eboot
```

Use a new output directory and keep the reports private. The tool uses
the static compiler's discovery and inventory without building a worker or
executing guest code. Add `--libraries` for application PRXs selected by
the loader. Current discovery already covers the reachable worklist.
`--extended` can retry a fixed decode cutoff in an older compiler checkout.
Large inputs can use several GB of RAM.

Compare `default_totals` and `totals` in `summary.json`. For the same
discovered sites, `accepted` matches `lowered`. Add `unsupported_sites` and
the counts in `checked_exits` to obtain `rejected`. The separate `trap_sites`
breakdown overlaps the checked exits. The `non_trap_rejections` count still
includes feature queries. Decode failures are counted separately.

Start with `forms.csv` for operand classes and compiler rejection locations,
then use `sites.csv` for offsets relative to each executable region. Rows
marked `extra` appear only in the wider scan. `mnemonics.csv` also counts
accepted forms. `indirect.csv` and `gaps.csv` show where static reachability
can be incomplete. Gaps can include padding or data.

## Static mapping conflicts

Use the application root with its metadata, executable and libraries. The
inventory probe uses the scoped loader plan without generating a worker
or executing guest code. A build configured with `-DPS5_CPU=OFF` is enough.

```sh
cmake --build "$BUILD" --target ps5_inventory_probe
"$BUILD/ps5_inventory_probe" --mappings "$SOURCE"
```

The JSON compares planned load segments with each other and with the
runtime's reserved regions. It includes zero-fill bytes, page rounding,
guard ranges and any selected graphics defaults. Read both
`mappings.default` (16 MiB secondary heap) and `mappings.extended_mappings`
(64 MiB secondary heap with `--extended-mappings`). Each has a
`conflict_count` and up to 64 `conflicts`. When `truncated` is true the
count still includes every pair. Each pair gives `overlap_bytes` and two
sides, `left` and `right`. A side identifies a runtime reservation or
zero-based module and load-segment indices. Module 0 is the entry image.
Set `PS5_IMPORT_REPORT=modules` for a private index of module names on
stderr. Keep this index local.

A successful probe can report blocked admission. Default-layout overlaps
block admission in this mode. An earlier failure such as
`native_tls_resolver_unverified` retains its own reason alongside any
mapping findings. If `mappings` is null the probe could not establish a
complete layout. An empty conflict list only covers the static plan.
Allocations made during execution are outside this check.

### Estimate allocation risks offline

```sh
"$BUILD/ps5_inventory_probe" --dynamic-risks "$SOURCE"
```

This includes the mapping report. For a complete plan, `dynamic_risks`
counts recognized allocator, virtual-memory, direct-memory and mapping
import symbols across selected images. The deferred count is a subset.
Callbacks, private allocators and indirect calls can escape this inventory.
An imported function may never be called.

For each arena, `image_overlap_bytes` measures the union of image
intersections. `largest_gap_bytes` is the largest contiguous span between
those images before any runtime allocations. A partial gap cannot make a
conflicting startup layout safe. Counts and gaps describe possible pressure
only. A null report means the loader could not establish the plan.

### Capture and replay a short allocation trace

Use a qualified CPU-enabled Release build for capture. The reader works
with CPU support disabled. The example runs guest code for up to four
seconds after qualification. Use an authorized application and keep the
session output and log private.

```sh
cmake --build "$BUILD" --target ps5_live ps5_inventory_probe
log=$(mktemp)
PS5_TRACE_ALLOCATIONS=1 "$BUILD/ps5_live" "$SOURCE" \
  --execute-scoped --unicorn --scoped-seconds 4 2>"$log"
"$BUILD/ps5_inventory_probe" --allocation-trace "$log"
```

A deadline can return a nonzero launcher status. Run the reader even in
that case. For stdin pass `--allocation-trace -`. Set the environment
variable to exactly `1` for a fresh session. A checkpoint load lacks a
record of earlier allocations and does not start a trace.

The opt-in records use ordered heap offsets and sizes. They omit absolute
addresses, paths and guest contents. Other diagnostics in stderr can include
private details. The existing non-Release `PS5_TRACE_SCOPED_MAP` option
remains independent.

The reader checks concurrent heap lifetimes, legal reuse, invalid frees and
reallocations, and reports allocator failures including fragmentation.
A committed realloc appears as a new allocation followed by a free.
Retained bytes include reserved callable slots. They do not imply a leak.
Virtual and physical overlap findings come from the runtime's own checks.
For a rejected direct allocation, `first_direct_failure` compares requested
bytes with the largest aligned gap in the requested interval. A rejected
request can be followed by a successful retry.

A `complete` result covers only the recorded session. Inspect `findings`
even on exit zero. Legacy map and direct rejection logs yield
`failures_only` without reconstructing heap lifetimes. The reader returns
nonzero for missing, invalid or incomplete traces, including the
200,000-event cap. Use one session per file, up to 64 MiB and lines shorter
than 8 KiB. A startup failure before capture produces `no_trace`.

## Preparation timing

The ARM_PREBUILD record measures preparation from request receipt in standby mode
or helper entry in command-line mode through signed worker readiness. It
excludes process startup and subsequent guest launch. Compare an empty
private worker cache and the next selection of the same image on the same
build under an exclusive host lease. A cold worker cache says nothing about
filesystem or compiler module caches.

- `extract_ms` includes loader metadata. `identity_ms` covers the build
  fingerprint and all extracted input hashes. `verify_ms` measures the cache
  check after taking the slot lock, including manifest, worker hash and strict
  signature verification on a hit.
- `emit_ms` includes `discovery_ms` inside the static discover call and
  `generation_ms` for the remaining generator work, including setup and
  closing the split headers. All three are zero on a cache hit.
- `compile_ms` is wall time, including serial assembly of the packed
  resume data after the C++ jobs. On misses, the C++ timings `owner_ms`,
  `slowest_image_ms` and `slowest_resume_ms` can overlap. `image_units` counts ordinary
  units only. `compile_workers` reports peak concurrent compilers and
  `compile_batches` reports how many started at each admission. Each
  completion frees a slot subject to the CPU and memory limits. Unknown
  memory capacity forces serial compilation.
- `total_ms` also includes setup, lock waits, publication, cleanup and the
  build identity recheck on a miss. Compare this total with 70 ms. A cache
  hit still requires runtime admission before execution.

## Launch milestones

Set `PS5_ARM_LAUNCH_TIMING=1` alongside `PS5_EXPERIMENT_ARM_STATIC=1` in
the picker. Run under the exclusive host lease. Keep stderr private and
share only aggregate durations. The picker forwards timing records without
forwarding the worker log. Its stdout report and cancellation path are unchanged.

- ARM_APP reports main to window setup and the synchronous cost of starting
  each standby. These overlap. The first ARM_LAUNCH measures spawn to ready through
  Python initialization and imports, including `preload_ms` inside helper main.
- Selection is the accepted picker choice before inspection. A repeat launch
  without a new selection starts at Launch. `selection_to_launch_ms` includes
  inspection and user delay. `selection_during_preload` marks early selection.
  Selection and Launch readiness waits are the positive remainders until
  imports finish. Only the latter blocks a submitted launch. It overlaps
  `launch_to_request_ms`, which ends when the helper has read the request.
- `selection_to_prepared_ms` includes all of the above after selection and
  `total_ms`. With CLI --source the origin is helper main by default.
  For a fresh process, a parent can pass its selection timestamp immediately
  before spawn as `PS5_ARM_SPAWN_NS` (Darwin Python time.monotonic_ns).
  `spawn_to_main_ms` is null without that timestamp. Label CLI runs separately.
- ARM_LAUNCH reports exec handoff to worker main, then successful admission
  from immediately before session preparation through owner validation.
  `entry_to_admission_ms` also includes qualification and loading.
  `selection_to_first_flip_ms` ends at the first retired realtime frame
  or completed scoped surface before presentation. Skipped draws and blank
  flips do not qualify. Missing milestones stay absent on failure or Stop.
  All selection totals are cumulative. Never sum overlapping intervals.

These measurements use the same Darwin uptime clock across processes. No
launch timestamp participates in the cache key. Disabled launches do not
sample the clock for these milestones, and timing stops after the first flip.

## Startup diagnostics

With detailed FEX timing enabled, the owner emits ARM_CHECKED_PROGRESS
before checked request 2^20 and each subsequent power of two. On teardown
ARM_CHECKED_SUMMARY includes the final partial interval, even if no frame
was reported. All fields are cumulative for one engine.

- `entries` and `native_charges` include generated work invoked by the
  adapter. The request breakdown and re-entry counters are owner-only.
- `requests = missing + zero`. A missing entry failed the owner lookup
  including bridges. A zero entry ran generated code without retiring.
- `steps` counts successful owner steps that spent budget. The current
  request is still pending in a progress line. `checked_retired` also
  includes checked adapter work and excludes host-completed jumps.
- `reentries` counts the first productive generated entry after a run
  of checked steps within the same owner call.
- `dynamic_misses` counts failed lookups inside generated dispatch after
  productive work. `refusals` counts explicit runtime refusals, including
  those after a productive prefix. These can overlap later requests.
- Compare `services` with SCOPED_CPU service and dispatch progress and
  the session's retired waits. Scalar service totals update on owner
  return. A quiet log alone cannot establish a wait.

A lookup miss alone identifies neither an indirect transfer nor rejected
lowering. For private offline analysis compare observed sites with the
same image's discovered instruction starts and lowering results. Separate
undiscovered starts, unsupported instructions and lowered interiors.
Keep observations out of static generation. Use complete flip records
for performance comparisons.

## Shared pipeline

| Stage | Existing implementation | Required control |
| --- | --- | --- |
| Selection | apps/macos/main.mm selectSource and run, SourceSession.mm, StartupModes.hpp, Runner.mm | Extend cold-only identity handling to bind selection generation and source digest. The relocated RX digest is separate. Test stale selection. |
| Automatic | experiments/live/main.cpp launch_live, run_live_session, prepare_scoped_entry | Require arm_session_active after prepare_arm_session. The scoped caller can continue after refusal today. Fail required static admission before guest execution. |
| Discovery | tools/arm_native.py inventory, lower, continuations | Supply verified rows from bytes without changing trained input. Reuse the loop below. |
| Graphs | native_graph.py select and native_graph_emit.py emit | Share graph construction. Trace selection drops edges with fewer than two hits. Never invent visits. Require real roots and positive region charges on a linked fixture in S3. |
| Generation | arm_native.py emit and src/cpu/native_programs.cmake | Reuse compiled services, page bridges, graph offsets, frame and data offsets and state transfer where proven. Record exclusions. Keep Clang settings and Program descriptor shared. |
| Admission | native_program.hpp and arm_native.cpp Program::compatible, Dispatcher::validate_generation and admit | Pin ABI 1, generator 1, owner graph format 2 and checked scalar v1. Match the complete immutable image digest including gaps, spans and bridges. Use a fresh dispatcher per selection. Test wrong images and remapping. |
| Execution | fexcore.cpp run_native, arm_native.cpp Dispatcher::run and execute_resolved | Reuse Bank, direct tail calls, owned_lookup for dynamic targets, checked step and re-entry. No new mode branch inside dispatch. Verify retirement against the reference engine. |
| Memory and services | arm_host_spans.hpp, Machine::try_service and CheckedEngine::invoke_scalar | Reuse native memory and service fixtures. Preserve grants, GPU fences and precise faults. Never replay INT3 for a pending RET. Join workers before releasing code. |

Extraction and the single-image descriptor allow up to 256 MiB of file-backed
executable text below 2^47. The entire entry snapshot, including headers and
other segments, must still fit in 256 MiB. Reject
unsupported layouts explicitly. Generated blocks depend on the host's
private Machine and calling convention. Warm metadata requires prebuilt
bindings. S4 must prove loading in a signed worker. PS5_FEX_STATIC_HEADER
selects a different backend.

## Shared candidate API

For #1266–1268 use the keyword arguments on
`arm_static.discover(data, base, entry, limit=None, *, stats=None, seeds=(), providers=(), instructions=None)`.
The static path of `arm_native.main(*, seeds=(), providers=(), units=None)` forwards both
collections. The default needs only the verified relocated RX bytes, their
runtime base and the absolute entry PC. There is no profile or trace input.

- Supply proven starts as `seeds=[(offset, source), ...]`. Offset is an
  integer byte displacement from the start of this RX snapshot, not a file
  offset or runtime PC. Source is a nonempty stable category string such as
  `symbol`, `callback` or `jump-table`. Do not encode addresses in labels.
- For reachability-dependent work, supply independent functions in
  `providers=(pointers, tables)`. Each `provider(data, base, rows)` returns
  an iterable of the same pairs. All see the same immutable bytes and tuple
  of read-only rows per round. Rows contain absolute `pc`, contiguous `hex`
  and a sorted `sources` tuple. Provider views also include `branch`, either
  a terminal instruction ID and optional immediate target or `None`.
  An optional per-image `instructions` dictionary retains the value fields
  needed for lowering. Inventory verifies their bytes against each row.
  Decode each row separately. Rows split at
  leaders including call returns and conditional fallthroughs, and after
  64 instructions. Row order does not imply fallthrough.
- Only RX bytes are available here. Bind additional loader-verified facts
  from the same selection in provider closures. No implicit immutable data
  words, relocation records or resolved import signatures are available.
  Include any additional inputs affecting generation in the worker cache
  identity when wiring providers into the launcher. Skip unproven targets.
- Entry traversal runs first, followed by seeds and then provider rounds.
  Metadata admits up to 1,000,000 distinct starts per image. Above 500,000
  provenance rows, the extractor combines labels at each offset. If the
  distinct-start limit is exceeded, it reports overflow and emits no starts.
  Providers share a separate 500,000-proposal budget per round. Each
  batch is deduplicated and sorted before traversal.
  An established instruction wins over an optional interior or
  crossing start. Out-of-range optional starts are skipped. Mandatory
  overlaps still fail. An optional positive decode limit applies across
  all paths, including invalid attempts. Stop at a fixed
  point or after eight rounds. Check `stats['capped']` for incomplete work
  and `stats['skipped']` for rejected optional proposals or paths.
  New starts never authorize a runtime indirect edge.

`arm_native.candidates(rows, count, image=text)` returns the base and
normalized candidates with RX-relative offset, bytes, sources and optional
weight. Supply the same `native_warm.StartupText` as the owner. Legacy
standalone fixtures without an image use the lowest selected PC as origin.
Trained rows keep the stable top-count cut before duplicate shapes merge
at their highest measured weight. Empty publications reserve observed
starts only. Static rows carry no weight and bypass the cut.
`inventory` checks byte agreement and decoded boundaries including checked
instructions, then uses the shared lowerer and returns blocks, spans and
observed starts. Both routes derive return shortcuts with `continuations`.
Static graph selection still uses legal adjacency alone.

## Signed control

Use clean arm64 Release, patched FEX and Unicorn, generator Python
dependencies, BUILD_TESTING, PS5_CPU, PS5_FEXCORE, PS5_FEX_CHECKED_IR and
PS5_ARM_NATIVE_FIXTURE enabled, and PS5_CPU_AUTO_PGO disabled. Unicorn
requires access to the host cache line size.

```sh
cmake --build "$BUILD" --target native_owner_test native_differential_test
codesign --verify --strict "$BUILD/native_owner_test"
ctest --test-dir "$BUILD" -R '^cpu.native_(owner|differential)$' --no-tests=error --output-on-failure
```

Use LOOP from tests/cpu/native_owner.py at 0x1900000. Start EAX at
0xffffffff, EDX at 1 and ECX at 31. Require 124 generated instructions
in one productive entry, zero checked calls and a service trap at +10.
Reject the identical checked-only result as native evidence. Test changed
bytes and split mappings independently. Only the trained control may read
the synthetic profile. This proves retirement, not graph coverage.

## Frozen comparison protocol

1. Pin revision, image digest, inputs, dependencies, options and cache paths
   privately. Use signed arm64 Release workers on the same host on AC power.
   Keep the trained program as control. Give static preparation an empty
   cache without traces, profiles, warm hints or prior artifacts.
2. Timestamp selection, compilation, usable program, admission, retirement
   and first flip. Include discovery, generation, Clang, linking, signing
   and loading in cold preparation. ARM_WARM includes its compile time
   and excludes external builds. Test warm reopen and A to B to A.
3. Verify Automatic via `--window SOURCE --auto`. Its scoped renderer disables
   async GPU. Separately use tools/fex_bench.py with `--async-gameplay`
   and identical realtime arguments for both arms. Confirm lag one and
   Animal Well output through return 1940. Report first return separately
   from gameplay returns 1822 through 1940 inclusive (119 frames as in #1099).
4. Use PS5_ARM_OUTER_CLOCK and tools/arm_outer_clock.py with detailed timing
   off. CPU upper includes runtime and prefix. Add handlers, capture,
   publication and residual host wait once. Exclude calibrated GPU execution
   inside waits. Never add nested engine timers. Publish mean, median, p95,
   maximum and violation counts against #1250.
5. Separately enable PS5_ARM_DISPATCH_STATS, generated dispatch metadata and
   PS5_FEX_TIMING=1. Require admission, ARM_OWNER runs and positive ARM_NATIVE
   entries, charges and blocks. Inspect validation, rejections, ARM_LINKS,
   ARM_REGIONS and ARM_DISPATCH. Use tools/arm_runtime_criteria.py for checked
   attempts divided by productive ARM entries plus checked attempts including
   zero-progress retries. Publish only aggregate evidence.

## Compare the four rendered replays (#1269)

Start with the [181-flip diagnostic](#require-native-execution-in-scoped-benchmarks).
Keep it separate from the rendered replays. After a complete diagnostic,
use the frozen protocol above and keep each private replay in its own
`fex_bench` output directory. Save the chosen runtime settings in
`options.json` alongside the inputs, context, load monitor and exit status.
Use the same settings across runs except for these switches.

| Setting | Timing | Dispatch diagnostic |
| --- | --- | --- |
| PS5_FEX_TIMING | 0 | 1 |
| PS5_EXPERIMENT_ARM_OUTER_UPPER | 1 | unset |
| PS5_ARM_DISPATCH_STATS (build) | OFF | ON |

Set PS5_EXPERIMENT_ARM_STATIC=1 only for the static worker. Use
PS5_EXPERIMENT_ARM_HOST_TIMING=1 in both modes. Keep the selected
executable digest private. Do not pass profiles or warm hints to static
generation. Compare each cache condition separately.

```sh
python3 -B tools/arm_qualification.py "$TRAINED" "$STATIC" "$TRAINED_DIAG" "$STATIC_DIAG"
```

The report compares guest state, rendered captures, service counts, worker
counts and guest charges across all four launches. The timing pair supplies
CPU upper bounds and GPU-adjusted host costs. The diagnostic pair supplies
dispatch and instruction shares. The worst interval and number of misses
remain visible even if the pooled share is below 1%. A successful command
means the evidence was comparable. Inspect the individual thresholds.

The trace buffer holds 4,194,304 events per return. The comparison lists
saturated pre-window returns in `dispatch.counter_only_frames`. It still
checks the counters against cumulative deltas and requires the timing and
diagnostic runs for each owner to agree on every return. Any saturation
inside gameplay, missing record or malformed overflow fails comparison.
The standalone runtime criteria continue to require complete traces.

Keep separate receipts for the Release configuration, cold and warm
preparation, admission and first flip. Checked compilation excludes external
generation and linking (#1258). Worker counts alone cannot prove thread
identity or eliminate serialization (#1249). The synthetic
`runtime.static_worker` test compares A → B → warm A with reference service
and lifecycle records. Neither this fixture nor a replay comparison
establishes the held-out coverage or the complete #1250 gameplay gate.

## Build an owner program from one RX image

The compiler CLI accepts loader-confirmed file-backed bytes at their runtime
base and an entry address within that range. It does not take a package
path. Selection, signing and loading after launch are separate stages.

```sh
umask 077
python3 -B tools/arm_native.py --static "$RX_TEXT" --base "$RX_BASE" \
  --entry "$ENTRY" --output "$PRIVATE/combined.hpp"
```

Use this header in the [same generated build](arm-native.md#default-combined-runtime)
as trained input. Do not supply N0 rows, warm sites, traces or fallback logs.
The compiler checks the complete image even though only a subset of bytes
enters the instruction inventory.

The worklist starts at the entry, follows direct targets, both conditional
successors and known call continuations. It stops at returns, traps, indirect
jumps and invalid decodes. It never scans unreachable bytes for apparent
functions. ARM_STATIC reports aggregate discovery counts. Each attempted
start permanently marks a byte, so at most one attempt per RX byte is possible.
Overlapping encodings and an empty native graph fail generation.

The signed worker launcher also passes `arm_pointers.pointers(slots)` as a
discovery provider. It tracks RIP-relative addresses, complete RX words and
64-bit register copies only within a single row. A call must consume the
pointer as its target or in the declared argument of a known callback or
thread creation import. Stores and unknown effects clear the proof. The
provider never changes runtime call resolution.

For an offline comparison, request `--callbacks PATH` from `ps5_native_text`
alongside the RX output. This private file pairs each absolute decimal PLT
slot with its argument register. The launcher hashes it into the worker
cache key. Use the same slot map and provider for generation and coverage.
The standalone command above uses entry traversal alone.

Both inputs share instruction lowering, graph bounds, legality checks,
graph emission, offsets, state transfer, service code and the owner ABI.
Without a trace each legal adjacency contributes one unit of connectivity.
Entry and external destinations take priority as roots. No measured weights
are supplied to memory and register optimizations. N0 publication-based
page bridges and warm hints are absent. Unresolved targets retain the
ordinary native lookup and checked fallback.

Build native_static_test and native_static_units_test alongside native_owner_test.
Run the signed cpu.native_static, cpu.native_static_units and cpu.native_owner
controls and the cpu.native_static_discovery, cpu.native_static_decode,
cpu.native_static_resume, cpu.native_static_schedule,
cpu.native_graph_plan and cpu.native_startup tests. The static loop requires
positive ARM_REGIONS charges in addition to native retirement. The wrong-image
control must execute zero generated instructions.

## Require native execution in scoped benchmarks

Use the signed worker printed by the preparation command above (omit
`--launch`). Pass the same game source to the worker and benchmark.

```sh
python3 -B tools/first_submission.py "$WORKER" "$GAME" --native-arm64
python3 -B tools/skip_draw.py "$WORKER" "$GAME" --native-arm64 --flips 181
```

The scoped selector requires a compatible generated program and successful
admission before execution. Checked fallback remains available for uncovered
instructions. The generic packaged startup test keeps its existing defaults.
The first command measures through the first graphics packet. The second
validates counters for every flip and reports the share of precompiled
guest charges between flips 1 and 181. Neither result measures rendered
gameplay or the percentage of dispatcher calls. The trained coverage gate
remains separate.

For offline investigation, run
`python3 -B tools/audit_static_candidates.py RX_FILE BASE ENTRY` on the
loader-extracted image. It counts direct call targets and short conditional
backedges outside entry-rooted discovery. Embedded data can resemble code.
These counts are speculative and never change the production inventory.

## Indirect CALL lookup experiment ([#1575](https://github.com/coma8765/gta5-port-macos/issues/1575))

Keep the ordinary resolver. A private one-entry cache reduced lookups
during skip-draw execution. The lag-one Metal replay stopped before
returning a frame on both arms, so the rendered probe rate and CPU
benefit remain unknown.

### What the cache could reuse

The trial on `7169e4db` used 256 slots per dispatcher. The low eight
bits of the CALL site selected a slot. A hit required the full site
and the current target to match within the admitted main image. Only
successful ordinary lookups could populate a slot. Both text validation
and the fast path for disjoint permission changes cleared the cache.

The diagnostic build marked a CALL only after the target read, executable
check and return push succeeded. It counted actual resolver invocations
at the next dynamic exit. Jumps, returns, direct calls, service handling
and checked retries were counted separately. The same diagnostic build
tracked a second distinct target per site with identical eviction and
invalidation rules.

### Animal Well 01.000.011

These are separate diagnostic skip-draw runs. Rates include bypasses.
The control made one full probe per committed indirect CALL.

| Phase | Calls per run | Control probes | Hits | Misses | Bypasses | Trial probes | Trial probes per 1,000 calls |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Through submission 1 | 1,619 | 1,619 | 1,082 | 532 | 5 | 537 | 331.69 |
| Intervals 2–181 | 104,386 | 104,386 | 91,606 | 12,780 | 0 | 12,780 | 122.43 |

A second target added no hits in either phase. In intervals 2–181 the
cache removed 87.76% of CALL probes, or 1.05% of the control's 8,689,670
dynamic lookups. Resolver time on trial misses averaged 74.9 ns through
submission 1 and 36.8 ns afterward, including clock overhead. These
samples exclude the slot check. Guest and service charges varied between
launches, including between baseline runs.

The signed Release `-O3` baseline and trial included #1566 and #1567.
They ran on the same 12-core M3 Pro on AC power under the benchmark lease.
Both passed the 181-submission check with detailed timing off and on.
The first submission retired 19,427,625 checked instructions in each
run. Intervals 2–181 had zero checked calls, checked retirements or
runtime compilation.

The baseline, trial and diagnostic Metal launches admitted the static
owner and reached `dispatch_limit` after 129,914 dispatches across three
execution slices. Their terminal reports matched after excluding timing
fields. Another worker was active on the host. There were zero returns,
zero captures and no valid pairs to score over returns 1822–1940.

### Regression coverage

At one stable synthetic site the trial made one full probe for 10,000
eligible calls, with 9,999 hits, one miss and zero bypasses. Separate
uninstrumented runs matched across 10,265 synthetic states. Cases
included alternating and conflicting targets, independent images,
remaps, failed reads and pushes, budget cuts, services and cancellation.

The `cpu.native_static` and `cpu.native_static_units` fixtures retain a
case where the return push overwrites the target slot. Both compare
reference and native execution on repeated and changed targets, with
and without a budget cut immediately after the CALL.

## Bounded switches and virtual calls

The static worker passes `arm_tables.targets` to discovery. The optional
`ps5_native_text SOURCE NEW_FILE --tables PATH` output contains only isolated,
file-backed read-only segments from the selected snapshot. Each record has
two little-endian uint64 fields (runtime base and length) followed by the
bytes. The export is capped at 64 MiB. The worker key includes its digest.
Keep this file private alongside RX and delete both after generation.

For offline comparisons pass the same provider to `static_inventory` using
`partial(arm_tables.targets, readonly=tuple(arm_tables.ranges(snapshot)))`.
The provider checks unsigned fallthrough guards and RIP-relative bases,
then reads signed table-relative dwords or absolute runtime pointers.
For a 32-bit comparison it requires a zero-extended index before using
the full register. A 32-bit ADD with an immediate bias also clears the
high half. The provider tracks conditional moves back to a defining write
and recognizes matching stack spills of the pre-subtraction index.
For a byte or word subtraction, the preceding MOVZX must copy that exact
low register into the value saved by the full-width spill. The reload
must use the same stack slot and the subtraction must preserve its base.
A frame-pointer spill needs a local zero-extension proof. Interleaved
VMOVSD, VCVTSD2SS and MOVZX instructions must target registers and
preserve the registers used to load the table and select the destination.

A virtual slot requires an immutable receiver and a constant slot in its
immutable table. Virtual slots retain their 256-entry limit. The provider
examines up to 1,024 cases per switch and 16,384 slots per round.
The entire switch table must fit in one immutable range.
Shared discovery handles boundaries and recursion.
New starts do not specialize the branch. A changed or unrecognized target
still goes through the existing dynamic lookup and checked fallback.

## Loader metadata seeds

The launch helper requests a private `--seeds PATH` from `ps5_native_text`
alongside RX. Both outputs use the same pinned snapshot. The worker key
includes both digests. To reproduce this provider offline, pass the first
result of `arm_prebuild.read_seeds(path)` as `seeds` to generation and
[coverage comparison](static-coverage.md). Keep the file private.

| Input | ELF and mapped SELF | Synthetic test wrapper |
| --- | --- | --- |
| Functions | Defined, unversioned dynamic STT_FUNC with complete file-backed executable extent, plus DT_INIT | Same |
| Unwind | Read-only PT_GNU_EH_FRAME v1 index with signed 32-bit relative entries and matching x86-64 zR frame records in the same load | Unavailable |
| Relocations | Ordinary R_X86_64_RELATIVE including compact tables, with loader-checked writes and relocated values inside RX | Same |

Section-only symbols, unsupported encodings, unresolved symbolic bindings
and PLT records supply no starts. A stripped image may have no proposals.
The aggregate metadata report identifies the format, unwind status, distinct
proposals and per-source counts. An omitted category contributes zero.
Aliases retain source labels. Discovery decides which proposals survive
instruction conflicts and the shared budget. An oversized batch falls back
to entry traversal. No metadata is a visit count or runtime admission proof.

### Held-out guest calls

Generate a separate trained graph owner with `--call-events` and compile
the owner and CPU library with `PS5_ARM_CALL_AUDIT` defined. Under the
exclusive replay lease set `PS5_ARM_CALL_FILE` to the absolute path of
`calls.bin` inside a fresh private replay directory. Each return from
1881 through 1940 publishes a numbered file. Keep the inputs and all
numbered files local. Never use this build for timing.

Run `python3 -B tools/arm_call_coverage.py RUN INVENTORY RX TRAINED_HEADER`
with the static inventory from `static_coverage.static_inventory`.
Each committed guest CALL contributes its destination once. Jumps,
tail transfers, returns and the initial PC contribute nothing. The reader
requires complete boundaries, reconciled execution counts and a matching
image. Overflow, missing files, checked retirements or ambiguous fallback
instructions invalidate the window. The 99% set uses the same weighted
ordering as instruction coverage. A miss at the public entry stage is an
emitted interior. Actual runtime admission remains unknown.

### Attributing rendered checked work

Use a separate private Release build with
`-DCMAKE_CXX_FLAGS=-DPS5_ARM_CHECKED_AUDIT` on **all** C++ units, including
the generated owner. This changes private dispatcher state. Keep the normal
static compiler, inputs and launch settings. Leave `PS5_EXPERIMENT_ARM_OUTER_UPPER` unset. Set `PS5_FEX_TIMING=1` and
`PS5_ARM_AUDIT_AFTER` to the positive return immediately before the window.
End the replay at the last requested return. Capture stderr privately from
launch. The diagnostic writes guest PCs and can produce large logs. Never
score its clocks or publish the logs, worker or inventory.

Generate the inventory with `static_coverage.static_inventory` using the same
RX, entry, seeds, providers and complete owner header. For a partitioned
build, combine shared metadata (with the fixed page array declared static)
and the owner table for offline extraction. The extractor requires the
ordinary static layout without bridges. It checks the public table against
the lowered blocks. `block_lengths` records the minimum instruction budget
for each entry. An ordinary unsplit block requires its full length. A
validated interior resume and its split head can each start with one
instruction. An emitted instruction need not have a public entry.

To include the first return, capture an ordinary detailed replay with
`PS5_FEX_TIMING=1`. No event capture build is required for the rankings.
Use the inventory from the same static build. Supply the complete log from
launch and select any inclusive return window, for example

```sh
python3 tools/arm_checked_audit.py LOG INVENTORY --ranked --first 1 --last 1
```

The audit merges the 32 busiest call sites with the 12 sites retiring the
most checked instructions. It counts each site once per return and checks
the rankings against the cumulative native, owner and FEX counters.
`locations` groups the traffic by compilation stage. `unknown` includes
both the overflow bucket and the unlisted remainder. `residuals` reports
the two amounts separately per return. A public entry can decline to run,
and a site outside the image may be a host service stub. Neither observation
identifies a specific exit cause.

In an owner-only interval each checked call retires zero or one instruction.
With adapter traffic a call may retire more. `empty_min` and `empty_max`
preserve that uncertainty where the call ranking omits the exact count.
Use the event audit for the actual exit sequence after the first return.
Both reports are offline diagnostics. No log is used as compiler input.

Run `python3 tools/arm_checked_audit.py LOG INVENTORY --first FIRST --last LAST`.
The first marker establishes the baseline. Each subsequent marker closes
one return. The reducer checks the complete counter sequence, native entries
and charges, checked calls and retirements, owner requests and scoped returns.
On owner-only returns it also balances probes and retries. Events stream
without a fixed-size trace ring. Missing counters or inconsistent totals
invalidate the result.

- `N` records a native attempt with its exit target, including a refusal
  after a productive prefix. `P` records the resolved owner lookup before
  stepping. `S` marks a service handoff or completed scoped return.
  `C` records one actual checked call and its budget before charging.
- `origins` ranks whole runs by first cause, inventory stage, owner lookup
  and preceding native exit. A short budget requires an ordinary lookup
  and fewer remaining instructions than the target block requires. This
  includes a failed tail target after a productive prefix. A prefix alone
  does not identify the last edge as direct or indirect.
- `steps` independently partitions calls into initial attempts, subsequent
  steps and retries. An empty attempt spends no instruction. A matching
  checked successor stays in the run across budget renewals. A productive
  native invocation, service marker, discontinuity or window end closes it.
  `ends.reentry` requires checked progress and native retirement at the
  expected successor. `locations` counts each call at its own site.

The final snapshot can precede a service return. The reducer accepts an
empty guarded return with an optional memory refill only when the complete
handoff, probe, PC, budget, retry and shutdown counters agree. It reports
these calls separately as `drain_calls`. They do not enter the window.
