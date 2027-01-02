# Static ARM64 recompilation

The local macOS launcher can compile x86-64 guest code **after selection and
before execution**. The result is a signed build of `ps5_live` with ARM64 code
for the selected executable and eligible application libraries. The generic
build supplies the [shared runtime](README.md). The compiler generates C++
for guest instructions and uses the build's Clang commands to produce native
objects.

Static compilation covers the instruction paths the compiler can discover
and lower. The admitted ARM64 dispatcher can request checked execution
for gaps. FEXCore and Unicorn support this fallback. Metal shader compilation
has a [separate cache](../../experiments/live/window_shader_store.hpp).

```mermaid
flowchart TD
    S["Picker or CLI"] --> X["Extract executable ranges and metadata"]
    X --> K{"Valid cached worker?"}
    K -->|Miss| G["Discover x86-64 instructions and emit C++"]
    G --> B["Compile, link, sign and publish"]
    K -->|Hit| P{"Launch requested?"}
    B --> P
    P -->|No| T["Print worker path"]
    P -->|Yes| W["Launch signed worker"]
    W --> A{"Does the loaded image match?"}
    A -->|No| R["Stop before guest execution"]
    A -->|Yes| D["Dispatch at the guest PC"]
    D -->|Eligible entry| N["Run generated ARM64 code"]
    D -->|Missing entry or no progress| F["Request checked execution"]
    N -->|Continue| D
    F -->|Progress| D
```

For isolated preparation measurements and warm-hit checks, use the
[cold-build audit](COLD_BUILD_AUDIT.md).

## Selection and launch

[Static launch is opt-in][config]. Use a clean macOS arm64 Release build
with Unix Makefiles, testing, `PS5_CPU`, `PS5_FEXCORE`, `PS5_FEX_CHECKED_IR`
and `PS5_ARM_STATIC_LAUNCH` enabled. Disable `PS5_CPU_AUTO_PGO` and
`PS5_SSH_BENCH`. Keep the checked Unicorn return interface, fixed pages and
service resume enabled. Use Python 3.10 or newer with Capstone 5.0.7 as in
the [CI build recipe][ci]. The [local picker][local] requires the build
tree and compiler.

Follow the [build instructions](../../README.md#build-and-test) from the
repository root. For the local picker, start the app with static selection
enabled, choose **Open…**, then **Automatic → Launch**.

```sh
BUILD="$PWD/build"
cmake --build "$BUILD" --target ps5_ui
PS5_EXPERIMENT_ARM_STATIC=1 "$BUILD/apps/macos/ps5_ui.app/Contents/MacOS/ps5_ui"
```

The [Prepare button](../../apps/macos/StartupModes.hpp) checks the session
layout without running guest code. **Launch** requests the signed worker.
A [profile-guided build](README.md#how-the-arm64-code-is-prepared) uses a
separate build directory. Static launch excludes prelinked program headers
and the [static generator](../../tools/arm_native.py#L790-L801) rejects
training traces.

The initial build links an [empty program registry][unbound]. Two entry
points feed the same [preparation helper][main].

| Entry point | What happens |
| --- | --- |
| Picker with `PS5_EXPERIMENT_ARM_STATIC=1` | [Inspection][inspect] records the entry file's SHA-256. The [preloaded helper][standby] receives [one request][request] with the source path and digest, then replaces itself with `ps5_live --window SOURCE --auto`. Stop continues to address the same process. |
| `tools/arm_prebuild.py --build-dir BUILD --source SOURCE` | Without `--launch`, the helper prepares the worker and prints its path. With `--launch`, it inspects the entry if no digest was supplied and replaces itself with the worker. The default arguments are `SOURCE --auto` for headless execution. |

Use `--launch` to let the helper set `PS5_EXPERIMENT_ARM_STATIC=1` in the
worker process. Printing a worker path leaves the calling shell unchanged.
A digest mismatch during extraction stops the helper with `static_image_failed`,
the [general error for a failed extractor process][extract-error].
The [worker consumes the selection digest][pin] before qualification
and [checks the entry again][verify] when loading the session. A mismatch
at that stage reports `selected_executable_changed`.

## Extraction

[Every preparation][prepare] calls [`ps5_native_text`][extract], even on
a cache hit. It takes a bounded snapshot, checks any supplied entry digest
and asks the loader for the guest address layout. Each image needs
[one file-backed executable range][ranges] containing its entry. The
extractor records the range's guest base, bytes and entry address.
It also writes callback slots, eligible read-only table data and
[candidate instruction starts][seeds] from initialization, function
symbols, relative relocations and unwind information.
For validated x86-64 `zR` unwind records, the extractor also writes the
function length next to its start. If an extent crosses the next indexed
start, the loader keeps the starts and omits the lengths for that image.

For a supported main executable with packaged dependencies, the loader
[follows application libraries][libs] under `Media/Modules/`.
Extraction and scoped startup use the same aligned placement for each PRX.
The loader accounts for zero-fill, page rounding and no-access segments before
assigning export addresses. It leaves room for the larger secondary heap so a
worker can run with either heap size. The session maps only its selected size.
The loader reserves the 4 KiB locale page only when a binding needs it.
The main thread's 4 KiB control page at FS is always reserved. Once the
loader knows the full module list, it packs the TLS templates below FS in
module order and reserves the resulting page-rounded extent. A binding to
either runtime register-defaults function also reserves all four graphics
banks, including their gaps and guards. The loader repeats placement with
these ranges and relinks moved images from the same snapshots. This lets a
later dependency grow TLS without overlapping an earlier PRX.
If no bias fits before the plugin arena, placement fails with
`native_placement_exhausted`.

The [manifest reader][manifest] checks the ordered indices,
entry bounds and disjoint executable ranges. Each image gets its own
discovery budget. All images share one worker.

## Worker cache

The helper computes the key before spending time on instruction discovery.
Three checks answer different questions.

| Question | Evidence |
| --- | --- |
| Did the user select this entry file? | The optional selection digest covers the entire main executable. |
| Can this build reuse an existing worker? | The [build fingerprint][fingerprint] covers the recipe, selected tool and source inputs, Python version and build artifacts. The [cache key][prepare] adds the main base and entry, digests of the executable range, callbacks, tables and seeds, and ordered [library identities][library-id]. Each library contributes both whole-file and executable-range digests. |
| Does the worker match the current mappings? | [Runtime admission](#runtime-admission) checks mapped bytes, including gaps without generated code. |

Under a per-key lock, [`valid`][valid] checks ownership and permissions,
the executable, the manifest key and binary digest, and the code signature.
A hit skips generation, compilation, linking and signing. Extraction,
verification, CPU qualification, admission and guest startup still take
time. A changed build or input can cause a miss at the same source path.

On a miss the helper keeps the per-key lock and joins a
[per-user queue](../../tools/arm_admission.py) across build roots.
The ticket keeps its original position through signing. A later generator
cannot take the place of an earlier job when it starts compiling.

Generation normally runs alone. One later helper can overlap a live small
compilation if both have identical build and extracted input identities
before the display label is added. The private ticket holds a digest for
that comparison. The queue checks whether two copies of the earlier
reservation fit both CPU and half-memory budgets. Each reservation charges
all generated compiler inputs plus the Darwin peak RSS of the helper and
its largest completed child. This is an estimate. The second helper checks
its own generated headers and fresh capacity before compiling. Unknown
capacity, full queues, oversized units and audited preparations require
exclusive access. Different build fingerprints prevent sharing even when
the source is the same. For example, separately created link objects can
have identical bytes, relative paths and timestamps but different inodes.

The helper passes its locked file descriptor to child commands alongside
any audit lease. The last close releases the reservation. The next queue
scan removes abandoned tickets. A waiter times out after one hour without
observed progress. Admission, generation, completed compiler batches,
assembly units and linking mark the private lock files. Waiters compare
modification stamps for change and use a monotonic clock for elapsed time.
The queue tracks only its oldest blocker and relays progress to callers
waiting for the same key. Later arrivals and polling cannot extend a
stalled owner's wait. A single stage without a completion for an hour
can still time out its waiters. The [process tests](../../tests/cpu/test_arm_admission.py)
use private locks and simulated capacity.

The helper builds in a private temporary directory. It checks
the build fingerprint again and publishes `ps5_live` and `manifest.json`
in `BUILD/.arm-static/<key>/`. The temporary extracted files and generated
units are discarded. Treat this directory and the toolchain as trusted
local inputs. Keep generated workers out of source control.

## From guest instructions to ARM64

Use the [offline reference and replay checks](STATIC_REFERENCE.md) to
compare compiler changes separately from timed worker preparation.

1. **Discover reachable instructions.** [`discover`][discover] starts at
   the entry, follows direct branch targets and keeps known continuations,
   including the return PC of an indirect call. It then considers metadata
   seeds and [callback and jump-table targets][providers]. Mandatory paths
   take priority over optional proposals. Discovery attempts each start
   offset at most once, including failed decodes. The verified executable
   range therefore bounds the work without a fixed instruction cutoff.
   Unreachable bytes can remain gaps. Explicit diagnostic limits and the
   independent seed, provider and round limits can still stop discovery.

   [Callback discovery](../../tools/arm_pointers.py) follows the declared
   import kind to its argument register within one row. The final stable
   pass keeps each distinct kind, target and call site in the target row's
   `callbacks` tuple. Both offsets are relative to that image's RX base.
   Older register-only slots still propose starts without typed evidence.
   These records grant no permission to dispatch or specialize a callback.

   The worker and offline analyzer share a [strict relative switch
   recognizer][switches]. An unsigned guard, a low-bit mask or a zero-extended
   byte must bound the index. All slots must fit in one read-only range and
   lead to instruction boundaries in the dispatching function that agree with
   known decodes. A conflicting table reference rejects the table. The
   recognizer uses at most 1,024 slots per table and 16,384 additional slot
   reads per image across all rounds, including rejected reads. The jump
   remains dynamic. Without validated lengths, only the original providers run.
   The [discovery plan](STATIC_DISCOVERY_PLAN.md) tracks remaining switch,
   metadata and reporting work with its regression checks.

2. **Lower and group.** [`inventory`][inventory] checks instruction
   boundaries and calls the [instruction lowerers][lower]. Supported
   instructions become C++ operations. Deliberate checked exits such as
   `CPUID` and unsupported forms leave gaps. Contiguous bytes become spans,
   and blocks split at entry points, discontinuities or 64 instructions.
3. **Select graphs and emit code.** [`select_static`][graphs] groups legal
   edges without a training trace. The [main image needs a graph][required].
   Automatic builds rank groups by connectivity. For an offline comparison,
   `arm_native.py --static` also accepts `--static-graph-policy pruned` or
   `--static-graph-policy structural`. Both keep the entry group, consider up
   to 48 groups and rank only blocks reachable after limiting return choices
   and selecting roots. The structural policy reserves space for cycles
   before the cutoff. Its [score][profit] estimates register reuse and the
   cost of exits, refreshed proofs and duplicated instructions. These
   estimates never populate observed edge counts or grant memory access.
   Both policies retain at most 12 disjoint graphs with up to 64 nodes,
   eight roots and four targets per return.

   A library can remain [entirely checked][library-rule]. Graphs optimize a
   subset of blocks. Other lowered blocks keep [ordinary or shared entry
   points][entries]. The [block planner][compact] keeps dedicated functions
   for planned graph nodes and for cycles whose sorted block lengths occur
   at most 4 times in the image. A cycle here is a strongly connected
   component with multiple nodes or a self-loop. The planner then follows up to 16
   control-flow edges from any of those nodes, including direct callees and
   return continuations. A helper called in a loop can run on every iteration
   even when it is outside the cycle. Breadth-first traversal keeps the
   shortest distance to shared helpers independent of traversal order.
   The length comparison estimates the cost of duplication. It never
   establishes instruction equivalence. Other heads use [compiled bodies][resume]
   in the [resume unit][resume-unit] with their own operands and exact
   instruction boundaries. These bodies also handle short budgets and
   interior entries. The worker generator writes [packed resume tables][tables]
   for sites, operands, pages and chunks as raw binary files. This keeps
   their hexadecimal expansion out of Clang's source-location space.
   Each image has distinct symbols derived from its validated base address.

   For each image with resume sites, the first ordinary unit defines the
   immutable block targets in ordinal order. Dedicated heads name their
   block function. Compact heads name that image's shared resume function
   directly. The second ordinary unit defines the step function pointers
   in the order used by the packed sites. Each image has its own namespace
   for step handlers. The resume unit indexes both arrays through typed
   declarations. This keeps LLVM from traversing the initializers while
   optimizing each handler.

   The [emitter][units] targets 18,432 dedicated instructions per ordinary
   compilation unit, with 2 to 24 units per image. It rotates groups of up
   to 128 adjacent blocks across units and keeps graph wrappers together.
   The [owner unit][combined] combines the images' address tables and
   descriptors into a single program. For each image with native spans,
   the [generator](../../tools/arm_spans.py) streams their bytes in guest
   address order into a private payload. It emits a single `spans.o` in
   guest address order, independent of library load order. Each 24-byte
   `Span` carries the guest PC, a pointer relocation with a byte offset
   into that image's payload, and the length. Gaps take no storage.
   A checked-only library retains its image descriptor without a payload.

   The [entry writer](../../tools/arm_entries.py) produces one ARM64
   Mach-O object in image address order. Each 16-byte record has the exact
   guest instruction PC and an unsigned pointer relocation. Dedicated
   heads refer to their generated block function. Compact heads and interior
   PCs refer to the shared resume function of their own image. The owner
   checks the C++ layout and calling convention and declares the exact
   extent of the external `Entry` array. Standalone headers still include
   their tables so they can compile without a separate link input.
4. **Build the worker.** [`compile_worker`][compile] reuses the CMake
   compile command for `arm_native.cpp`, substituting each generated
   header for `PS5_ARM_NATIVE_HEADER`.
   The owner declares both typed arrays with exact extents. It also emits
   one constant layout probe into a debug section that the linker discards.
   Before linking, the helper checks the compiler's actual ARM64 object
   for the expected PC, unsigned relocation to the probe symbol at byte 8
   with addend 3, and length 5 at byte 16. This checks the private
   `std::span` representation with the same compiler, headers and flags as
   the owner. An unknown layout stops preparation before signing.

   The [Clang job queue](../../tools/arm_prebuild.py#L525-L612) estimates
   512 MiB plus 32 times the generated source bytes per job and budgets
   half of available memory. A unit larger than the budget can run alone.
   With more units than CPUs, the scheduler can bring forward units
   larger than one CPU's share of the text, preserving order within each
   group. It fills free slots as jobs finish. The [queue tests](../../tests/cpu/test_arm_compile_schedule.py)
   cover both memory limits and scheduling order.

   After the C++ jobs finish, the helper assembles each image's span
   bytes and optional resume tables as separate Mach-O objects with
   private symbols. Each `.incbin` reads a file in that image's private
   staging directory. The linker places the pointer-free resume tables
   from all images in a single read-only, non-executable `__PS5_RESUME`
   segment. Mach-O chained fixups use a 16-bit page count per segment.
   Keeping these bytes out of `__DATA_CONST` leaves more room for span
   and entry pointers within that limit.

   The helper checks both direct objects against their generation digests.
   The span object follows the owner immediately, keeping its pointer
   slots in `__DATA_CONST,__const` ahead of the raw payloads. The entry
   object comes last among the generated objects. The cold audit requires
   exactly one `-Wl,-segprot,__PS5_RESUME,r,r` after that object and
   before `-o` when resume data is present. It rejects that option
   otherwise. All generated objects precede the unbound archive member.
   The helper applies an ad hoc signature with the project entitlements
   and verifies the signature.

## Runtime admission

The [launcher][launch] validates the requested CPU configuration and
qualifies the backend. In a static Automatic session, [the session
setup][admission] requires a validated native program before the first
guest instruction or checkpoint restore. The project calls the admitted
program the **owner** because its dispatcher controls guest execution.

[`Dispatcher::validate_generation`][validation] compares generated spans
with guest memory. It also checks that each complete executable range is
immutable and its SHA-256 matches the program descriptor. This includes
the main image and every compiled-in library, even one with no generated
blocks. Ambiguous matches fail. If the executable mappings change, the
dispatcher invalidates the old authorization. [`admit`][admit] can only
resume the originally admitted program. Failure of the required [initial
check][require] stops the launch with `arm_program_not_admitted`.

## Dispatch and checked execution

The [live session](../../experiments/live/scoped_live.cpp#L2366-L2374) selects
`cpu::native_arm64()`. FEXCore and Unicorn are deprecated as standalone
launch choices. The [native engine](../../src/cpu/unicorn.cpp#L4016-L4021)
still uses the checked adapters internally.

[`FexExecutor::run_native`][run] passes guest registers, flags, the program
counter (PC) and remaining instruction budget to [`Dispatcher::run`][dispatch].
The dispatcher checks the mapping generation, fetch address, stop and
service boundaries, budget, cancellation and GPU fences before looking up
an entry by PC.

* A generated block commits completed work and the next PC. If a guard
  stops it partway through, the next lookup starts at the unexecuted
  instruction.
* A missing entry or zero progress can trigger a [checked FEX step][step].
  A refill consumes no guest instruction. After progress, dispatch can
  resume native execution at the new PC. If checked execution declines,
  the [outer CPU loop][reference] can resume Unicorn with the guest state.
* For some bounded slices the checked adapter handles the whole slice
  or its last instruction. The adapter can also use generated code.

For example, a block ending before `CPUID` can run natively. Checked code
answers the guest CPU query. If the following PC has a usable generated
entry, the dispatcher can return to ARM64 without building a new worker.

See [CPU execution and memory](CPU_RUNTIME.md) for the limits of a
checked memory grant, service continuations and first-touch compilation.
The [direct-call fusion study](STATIC_CALL_FUSION.md) measures how often a
small leaf returns to a block ending in a direct jump and which frame
proofs prevent the generator from fusing that path.

### Callback selection and lifecycle

A compiled entry answers where the scheduler can run guest code.
[Callback records](../../src/cpu/native_program.hpp) separately describe the
import signature and any proven key width. The [shared selector](../../src/cpu/arm_native.cpp#L994-L1024)
requires an admitted owner, current text generation, matching image range,
live target and kind. An absent signature at a known address returns
`wrong_abi`. A matching descriptor without a proof returns `unsupported`.
Neither result grants a key width. [Registry tests](../../tests/cpu/native_programs.cpp)
exercise both refusals beside a proven comparator at the same compiled entry.

[Qsort](../../experiments/live/scoped_qsort.hpp) can reuse a semantic proof
with `PS5_EXPERIMENT_CALLBACK_PROOFS=1` after live checks. Its existing
decoder remains available. [Bsearch](../../experiments/live/scoped_bsearch.hpp)
has an independent opt-in, `PS5_EXPERIMENT_BSEARCH=1`. Both switches default
to off. Unresolved comparisons that require guest execution use the
[checked frame](../../experiments/live/scoped_comparator.hpp) and ordinary
dispatch. Invalid targets still follow the service's error path.

The [four-way verification](CALLBACK_VERIFICATION.md) keeps both defaults off.
The following matrix separates proof reuse from compiled dispatch. No route
uses the title, a shader identity or a fixed guest address.

| Live capability | Route and decision |
| --- | --- |
| Trivial request or [verified narrow sort](../../experiments/live/scoped_live.cpp#L2141-L2159) | Existing synchronous service. No new proof credit. |
| Expanded unsigned sort | [Validate the key](../../experiments/live/scoped_qsort.hpp) at the live RCX target. Opt-in metadata can replace decoding. A miss still tries runtime verification. Keep the existing stable commit. |
| Nonempty isolated search | Only [main before worker creation](../../experiments/live/scoped_live.cpp#L1588-L1596) can opt into the [R8 unsigned dword loop](../../experiments/live/scoped_bsearch.hpp#L31-L87). Require the current proof, exact body, bridge and disjoint checked operands. Publish the frame and registers once. |
| Effectful or unproved comparator | Use the scheduled [guest call and return](../../experiments/live/scoped_comparator.hpp). A current compiled body runs through the [dispatcher](../../src/cpu/arm_native.cpp). An unknown entry keeps checked execution. |
| Changed target, image, epoch or ABI | [Refuse stale proof](../../src/cpu/arm_native.cpp#L994-L1024). Apply ordinary live validation, preserve faults and resume from committed state. |
| Lifecycle or other non-comparator | Keep the providers and scheduler below. No direct entry. |

The [compiled comparison study](../../experiments/live/callback_profile.md#side-effecting-compiled-comparisons)
at `9f7cb397` found one outer probe per productive entry. The miss after
return belonged to the continuation. In [20 generated comparisons](https://github.com/coma8765/gta5-port-macos/pull/2270),
moving all 20 bodies from checked to compiled execution added 20 entries
and 260 native instructions. This measured existing execution. There was
no duplicate entry lookup to remove and no measured gain from bypassing
a lifecycle hook. Direct entry remains disabled for every family below.

| Family | Scheduled behavior |
| --- | --- |
| Registration and destruction | [ScopedCxx](../../src/services/scoped_cxx.hpp) records exit hooks. [ScopedFinalize](../../experiments/live/scoped_finalize.hpp) stages the newest matching C++ record and removes it before invoking guest code. A nested walk can see new registrations. Plain atexit records stay separate. |
| Initialization | [Startup](../../experiments/live/scoped_initializers.hpp) and [plugin](../../experiments/live/scoped_plugins.cpp) continuations advance on checked returns. [ScopedOnce](../../experiments/live/scoped_once.hpp) tracks the owner and flag across nested calls. A nonzero low return word publishes success. The [live loop](../../experiments/live/scoped_live.cpp#L891-L900) wakes parked imports after resumption. |
| Thread creation and exit | [Workers](../../experiments/live/scoped_workers.hpp) receive their own stacks and TLS. The [scheduler](../../experiments/live/scoped_schedule.hpp) retains join ownership while [thread destructors](../../experiments/live/scoped_thread_exit.hpp) run in reverse order on the exiting thread. |
| Allocation | [Replacement callbacks](../../experiments/live/scoped_callback.hpp) check the calling frame on return. [JSON initialization and release](../../experiments/live/scoped_json_init.hpp) keep their own pending allocator state. |
| Graphics growth | The [context operation](../../experiments/live/scoped_live.cpp#L920-L934) checks the executable range and enters a [growth frame](../../experiments/live/scoped_growth.hpp) when more buffer space requires guest work. |
| Notification | [NP and NetCtl polls](../../experiments/live/scoped_np_callbacks.hpp) keep nested polls per thread, validate the target and advance after each guest return. |

The [signed worker regression](../../tests/runtime/static_worker.py) compares
three once requests under all four switch combinations. The first body fails,
a changed body succeeds and the published flag completes the third request
without a call. The [checkpoint guard](../../experiments/live/scoped_live.cpp#L722-L740)
rejects a save inside the first body. The [scheduler fixture](../../tests/runtime/scoped_workers.cpp)
checks two contenders across nested and outer wakes, cancellation, TLS
and deferred join publication. The [finalizer fixture](../../tests/services/batch12.cpp)
checks the guest write sequence across nested destruction.

## Verification

From the repository root, set `BUILD` to the configured static build.
The following checks use generated guests and need no game files. Confirm
all four tests appear before interpreting the result.

```sh
cmake --build "$BUILD" --target ps5_live ps5run ps5_native_text scoped_validation_fixture
ctest --test-dir "$BUILD" --no-tests=error -R '^runtime\.(native_text|native_libraries|native_seeds|static_worker)$' --output-on-failure
```

[`runtime.static_worker`][test] compares implicit and explicit native dispatch,
prepares the same input concurrently, switches A → B → A, rejects an
incorrect worker, repairs a damaged manifest and checks that a change
inside an uncompiled library gap changes the cache key.

### Trace a generated guest twice

Use the same Python environment as the build. This example asks the
[generated guest][fixture] for one graphics submission. Validation triggers
a [startup counter sample][submission] before rendering, so expect
`submission_ready` and zero retired submissions. On the second run, look for
`"cache_hit": true` and zero compile time in `ARM_PREBUILD`. Positive native
charges show that generated code actually ran. The first run can also hit
the cache if this build already prepared the same fixture.

```sh
(
  set -e
  scratch="$(mktemp -d)"
  "$BUILD/scoped_validation_fixture" "$scratch/guest" 1 graphics
  for run in 1 2; do
    PS5_ARM_LAUNCH_TIMING=1 python3 -B tools/arm_prebuild.py \
      --build-dir "$BUILD" --source "$scratch/guest" --launch --auto \
      --stop-after-first-submission --validate-runtime
  done
)
```

The temporary guest can be deleted after the check. The reusable worker
is in the build directory. For an ordinary headless launch, set `SOURCE`
to an authorized package or directory and run the helper without the
submission stop.

```sh
PS5_ARM_LAUNCH_TIMING=1 python3 -B tools/arm_prebuild.py \
  --build-dir "$BUILD" --source "$SOURCE" --launch --auto
```

| Signal | What it confirms |
| --- | --- |
| [`ARM_STATIC`][library-rule] | Per-image counts of decoded and lowered sites. The inventory records deliberate checked exits by mnemonic separately from `unsupported`. A site can execute many times or never run. |
| [`ARM_PREBUILD`][main] | `cache_hit` and preparation timings. `emit_ms` includes discovery and generation. `key_wait_ms` measures acquisition of the per-key publication lock, including on hits. `admission_ms` measures per-user queue operations and waits across both phases, with zero on hits. The second phase overlaps `compile_ms`. Parallel unit times overlap. `total_ms` ends before worker execution. |
| [`ARM_STATIC_OWNER admitted=1`][require] | A linked ARM64 program passed admission. The same marker can appear for a pretrained program. Use the preparation record to identify a static build. |
| [`ARM_OWNER` and `ARM_NATIVE`][counters] | At profiling boundaries, compare changes in cumulative owner runs and fallback requests with native charges and checked retirement. `ARM_NATIVE` starts with the sequence, probes, entries and native charges. The adapter can also run generated code. |
| [`ARM_CHECKED_SUMMARY`][summary] | At [worker teardown][teardown] with detailed timing and at least one owner run, check `owners`, `native_charges`, `requests` and `checked_retired`. A fallback request need not retire any checked instructions. |
| [`ARM_LAUNCH`][timing] | Worker entry, admission and first completed surface flip when reached. For a window, [`WINDOW first_presented=1`][presented] separately confirms presentation. |

The [picker forwards][forward] the preparation and launch records when
timing is enabled. Use the command line for detailed worker diagnostics.
An Automatic session may never reach a profiling report. Setting
[`PS5_FEX_TIMING=0`][detail] suppresses `ARM_OWNER` and `ARM_CHECKED_SUMMARY`.

[config]: ../../src/cpu/targets.cmake#L196-L236
[ci]: ../../.github/static-build.sh#L7-L20
[local]: ../../apps/macos/CMakeLists.txt#L23-L34
[unbound]: ../../src/cpu/static_unbound.hpp#L1-L8
[main]: ../../tools/arm_prebuild.py#L786-L899
[inspect]: ../../apps/macos/SourceSession.mm#L47-L64
[standby]: ../../apps/macos/Runner.mm#L74-L99
[request]: ../../apps/macos/Runner.mm#L150-L172
[pin]: ../../src/runtime/selected_executable.hpp#L41-L56
[extract-error]: ../../tools/arm_prebuild.py#L61-L65
[verify]: ../../experiments/live/scoped_live.cpp#L2158-L2173
[prepare]: ../../tools/arm_prebuild.py#L716-L782
[extract]: ../../src/cli/native_text.cpp#L90-L108
[ranges]: ../../src/runtime/native_text.hpp#L23-L102
[seeds]: ../../src/runtime/native_seeds.hpp#L12-L69
[libs]: ../../src/runtime/native_text.hpp#L106-L148
[manifest]: ../../tools/arm_prebuild.py#L165-L210
[fingerprint]: ../../tools/arm_prebuild.py#L104-L122
[library-id]: ../../tools/arm_prebuild.py#L151-L162
[valid]: ../../tools/arm_prebuild.py#L488-L500
[discover]: ../../tools/arm_static.py#L68-L245
[providers]: ../../tools/arm_prebuild.py#L320-L337
[switches]: ../../tools/arm_switches.py
[inventory]: ../../tools/arm_native.py#L145-L210
[lower]: ../../tools/arm_native.py#L33-L56
[graphs]: ../../tools/native_graph.py#L228-L245
[profit]: ../../tools/native_graph.py#L286-L310
[required]: ../../tools/arm_native.py#L958-L962
[library-rule]: ../../tools/arm_native.py#L892-L901
[compact]: ../../tools/arm_prebuild.py#L213-L271
[units]: ../../tools/arm_prebuild.py#L274-L317
[entries]: ../../tools/arm_native.py#L430-L451
[resume-unit]: ../../tools/arm_native.py#L695-L721
[resume]: ../../tools/arm_resume.py#L151-L277
[tables]: ../../tools/arm_resume.py#L46-L66
[combined]: ../../tools/arm_prebuild.py#L397-L452
[compile]: ../../tools/arm_prebuild.py#L615-L712
[launch]: ../../experiments/live/main.cpp#L386-L431
[admission]: ../../experiments/live/scoped_live.cpp#L750-L757
[validation]: ../../src/cpu/arm_native.cpp#L943-L992
[admit]: ../../src/cpu/arm_native.cpp#L1026-L1035
[require]: ../../experiments/live/arm_launch.hpp#L12-L20
[run]: ../../src/cpu/fexcore.cpp#L3102-L3210
[dispatch]: ../../src/cpu/arm_native.cpp#L1047-L1134
[step]: ../../src/cpu/fexcore.cpp#L3211-L3265
[reference]: ../../src/cpu/unicorn.cpp#L2594-L2658
[test]: ../../tests/runtime/static_worker.py#L157-L390
[fixture]: ../../tests/runtime/scoped_validation_fixture.cpp#L1391-L1422
[submission]: ../../experiments/live/scoped_live.cpp#L1194-L1207
[counters]: ../../src/cpu/fexcore.cpp#L2724-L2760
[summary]: ../../src/cpu/fexcore.cpp#L787-L797
[teardown]: ../../src/cpu/fexcore.cpp#L2266-L2269
[detail]: ../../src/cpu/fexcore.cpp#L2175-L2184
[timing]: ../../experiments/live/launch_timing.hpp#L32-L61
[presented]: ../../experiments/live/window.mm#L134-L140
[forward]: ../../apps/macos/Runner.mm#L39-L64
