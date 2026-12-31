# FEXCore execution on Apple Silicon

> **Archived instructions**
> Live execution now requires an admitted ARM64 dispatcher. FEXCore and Unicorn only handle fallback work. The standalone selectors and benchmark commands below are historical. See the [current launcher instructions](../../README.md#reproduce-the-experiments).

On macOS ARM64 with the checked FEX frontend, Automatic and
`ps5_live IMAGE --execute-launch` select the primary continuous FEX JIT.
This includes the window and shared runtime channel. FEX translates guest
code to ARM64 and retains checked Unicorn fallback. The worker logs
`CPU_BACKEND fexcore` when it constructs the engine. Prepare and diagnostic
stops do not opt into automatic FEX.

Use a separate build without a generated header to request reference
execution or collect coverage, N0 and edge-training traces. Generated
builds reject backend overrides on normal launches. Checkpoint diagnostics
retain the Unicorn state format.

## Prepare generated ARM64 blocks

With a trusted `PS5_ARM_NATIVE_HEADER`, normal and fresh scoped launches
using checked primary FEX try generated ARM64 blocks first. FEX hosts the
shared CPU state and continues at the current guest PC on a miss, declined
guard or unsupported instruction. Generated primary launches use the
[combined runtime](arm-native.md#default-combined-runtime) automatically.
Regenerate old headers with matching startup text and graph trace and
rebuild the FEX prefix with the current code-buffer patch.

Use Python 3.10+ with Capstone 5, a checked FEX prefix and a [reduced N0
profile](fex-n0.md) containing `blocks.jsonl` for the authorized guest build.
Choose a fresh absolute private directory outside the checkout. The header
is executable C++ source. Keep it, the profile, logs and binaries local.

```sh
set -eu
umask 077
mkdir "$PRIVATE"
python3 -B tools/arm_native.py --profile "$REDUCED" --blocks 16000 --arm-runtime \
  --startup-text "$RX_BASE" "$RX_TEXT" --graph-trace "$TRAIN_TRACE" \
  --output "$PRIVATE/program.hpp"
cmake -S . -B "$PRIVATE/build" -DCMAKE_BUILD_TYPE=Release \
  -DFEX_ROOT="$FEX_ROOT" -DUNICORN_ROOT="$UNICORN_ROOT" \
  -DPS5_FEXCORE=ON -DPS5_FEX_CHECKED_IR=ON -DPS5_CPU_AUTO_PGO=OFF \
  -DPS5_ARM_NATIVE_HEADER="$PRIVATE/program.hpp"
cmake --build "$PRIVATE/build" --target ps5_live --parallel 2
```

To embed multiple programs in one executable, use a fresh build directory
and replace the single header option with a quoted list of absolute paths.

```sh
cmake -S . -B "$PRIVATE/multi" -DCMAKE_BUILD_TYPE=Release \
  -DFEX_ROOT="$FEX_ROOT" -DUNICORN_ROOT="$UNICORN_ROOT" \
  -DPS5_FEXCORE=ON -DPS5_FEX_CHECKED_IR=ON -DPS5_CPU_AUTO_PGO=OFF \
  -DPS5_ARM_NATIVE_HEADERS="$PRIVATE/a.hpp;$PRIVATE/b.hpp"
cmake --build "$PRIVATE/multi" --target ps5_live --parallel 2
```

Each session checks every candidate against immutable executable bytes
before using its entry table or warm hints. Exactly one program must match.
After a text change the dispatcher checks again. If two profiles cover the
same executable, combine their inputs before generating a header. Listing
both headers can create an ambiguous match and force checked fallback.
A missing PC in the selected program also falls back, even if another
program contains that PC. No headers are loaded at runtime.

Use the original single-header option for `PS5_ARM_FIXED_PAGES`, which
specializes one page table at compile time. The plural option cannot be
combined with the single-header option or the generated test fixture.

To cover a missing block, regenerate from an expanded profile or replace
`--profile "$REDUCED" --blocks 6000` with `--raw "$TEXT" --base "$PC"`
for a known executable byte range starting at its loaded guest address.
Rebuild in a fresh directory. The launcher cannot add generated blocks
during execution. See [startup coverage](arm-native.md#include-code-published-before-the-gameplay-window)
for additional eligible sites.

The dispatcher checks all compiled spans against immutable guest text
after each text generation change. Any mismatch disables the program until
revalidation. In frame reports, positive guest charges (the fourth number
after `ARM_NATIVE`) confirm generated execution. `CPU_BACKEND fexcore` and
`FEX_STATS` alone cannot distinguish it from JIT execution.

## Scoped ARM64 startup

Fresh scoped launches also select checked primary FEX automatically. Without
the checked frontend, with `PS5_FEX_AUTO=0`, or with incompatible primary
settings, automatic selection falls back to plain Unicorn. Compare fresh
processes using the same application tree.

```sh
build/ps5_live "$GAME" --execute-scoped --unicorn --validate-runtime
build/ps5_live "$GAME" --execute-scoped --experimental-fexcore --validate-runtime
ctest --test-dir build -R '^runtime[.]scoped_fex$' --output-on-failure
```

The explicit scoped FEX selector requires the checked continuous primary frontend and keeps
Unicorn fallback. Conflicting continuous, primary or coverage settings
fail before execution. Check stderr for `CPU_BACKEND fexcore` and a
positive `native_instructions` value in `FEX_STATS`. Engine construction alone
does not prove native retirement. The generated test compares the terminal
import, service counts and retained call history against Unicorn.

For scoped Unicorn, `--experimental-arm64-batching` enables checked loops and
`--experimental-native-blocks` adds native blocks. Both `--unicorn` and
`--unset-experimental-arm64-batching` select plain Unicorn. Rosetta and FEX
AOT remain compatibility launch options.

Checkpoint save, load and observation automatically use plain Unicorn.
Explicit acceleration requests fail with `checkpoint_requires_unicorn`
before qualification or file access. The FEX engine supports
[scoped data unmapping and address reuse](fex-memory.md) during fresh execution.

Rebuild older FEX dependencies in a **fresh prefix** before qualifying
continuous execution. The `FEXCORE_CHECKED_VEX_MOVE_HIGH_V1` marker in
`FEXCore/HLE/SyscallHandler.h` identifies builds with corrected VEX.128
move semantics. Older binaries can leave stale bits in YMM registers.
Run the [vector memory and unmap tests](fex-memory.md#verification) when upgrading.

### Scoped CPU timing

Set `PS5_EXPERIMENT_SCOPED_CPU_TIMING=1` for a diagnostic scoped run.
All other values leave timing off. Stderr carries cumulative `SCOPED_CPU`
JSON records every million completed services (`progress`), at committed
indexed or chain flips (`indexed` or `chain`) before presentation, and on
exit from scoped execution (`summary`), including guest failures. Initial
and blank flips have no markers. The generated tests are
`runtime.scoped_validation_live` and `runtime.scoped_fex`.

The monotonic `elapsed_ns` clock covers scoped execution after loading and
engine construction. `dispatches` counts calls to the scheduler, including
retries of a parked event. `dispatch_ns` includes scheduling, waits, retries
and the engine. `engine_ns` counts completed engine runs inside that interval.
Use `dispatch_ns` once for the combined cost. `residual_ns` is elapsed time
outside dispatch, including services and graphics work. These wall times
include host idle time and any GPU waits. The separate
[`SERVICE_NS` diagnostic](scoped-first-read.md) measures handler thread CPU
time. Its samples overlap the wall intervals and must not be added to them.

Compare differences between consecutive verified gameplay flips in one
run. A checkpoint can restore service and flip counts while timing starts
fresh. A flip, a varied image or a terminal summary alone cannot establish
gameplay or a frame rate. Timing and logging add overhead.

## Build and selection

Use the normal Release CPU prerequisites and the same private collector as
for the control. To provide a prebuilt dependency, build it outside the checkout.

```sh
experiments/fex/build.sh "$PREFIX"
cmake -S . -B "$BUILD" -DCMAKE_BUILD_TYPE=Release -DPS5_CPU=ON \
  -DPS5_FEXCORE=ON -DFEX_ROOT="$PREFIX" \
  -DPS5_PRIVATE_SMEM_COLLECTOR="$COLLECTOR"
cmake --build "$BUILD" --parallel 4
ctest --test-dir "$BUILD" --output-on-failure
```

On a shared benchmark Mac, wrap foreground builds and capture commands
with the optional peer launcher. Multiple peers can run together. A peer
waits up to the requested seconds for an active benchmark, then exits
with status 75 if still busy. A benchmark encountering active peers
returns 75 immediately. Leave benchmark commands unwrapped because they
take the exclusive lock themselves. Unwrapped jobs can still contend.

```sh
python3 tools/bench_peer.py --wait 300 -- cmake --build "$BUILD" --parallel 8
```

To override automatic selection, put one selector immediately after
`--execute-launch`. Explicit FEX requests on a build without FEX fail before
guest startup. The original FEX flags retain their explicit mode behavior.

* `--experimental-fexcore` translates on demand.
* `--experimental-fexcore-aot` calls FEXCore CompileRIP ahead of the first
  dispatch. Give PS5_FEX_AOT_CACHE a dedicated private file path to reuse
  entry profiles. Leave it unset to use only static seeding. A miss at run
  time can still enter the FEX JIT.

The static library uses the MIT-licensed [Darwin port](https://github.com/JackTYM/FEX/tree/f11af159d180c7f906b43c4fa3fd660f493ee18f)
with pinned submodules and the existing allow-jit entitlement. No Linux
loader, Wine runtime or private TSO entitlement is required. Preserve
third-party notices including fmt, unordered_dense, xxHash, SoftFloat and
Cephes when distributing a binary. [Sogen](https://github.com/momo5502/sogen/blob/1c1ff2e/docs/fex-backend.md)
was an integration reference only. Its identity-mapped guest address space
and GPL code are not used here.

## Primary dispatch and isolation

With either FEX selector, every scheduler quantum enters the FEX dispatcher
first. Unicorn provides the saved context and compatibility execution.
Only unsupported code, a failed preflight or a precise boundary that splits
a compiled block can start the fallback. The fallback hook yields before
the next eligible full instruction hook. Checked TCG guards can keep
ordinary instructions inside the compatibility region. A repeated unsupported PC or 16 exits in
one quantum keeps the remaining mixed region in Unicorn through the next
runtime or scheduling boundary. The next quantum starts in FEX again.
This bounds transition costs but can sharply reduce FEX coverage.

```mermaid
flowchart TD
    A[PS5 guest] --> B[FEXCore dispatcher]
    B --> C[Native ARM64 regions]
    C --> D[Arithmetic and vectors]
    D --> E[Checked guest memory]
    E --> F[Native links and cached successors]
    F --> C
    C --> G{Execution boundary}
    G -->|System service| H[PS5 runtime]
    G -->|Unsupported region| I[Unicorn fallback]
    H --> B
    I --> B
    style B fill:#a7f3d0,color:#111
    style C fill:#a7f3d0,color:#111
    style I fill:#fde68a,color:#111
```

The loader installs owned host backing through uc_mem_map_ptr. A region
lookup cache checks guest permissions in 4 KiB units independently of host
page size. Only immutable executable bytes enter the compiler. A privileged
code write invalidates Unicorn translations and every native dispatch
rechecks the entire source span. The paused engine can remove ordinary
data mappings. Executable mappings cannot be removed this way.

The compiler decodes a bounded straight-line sequence, including an optional
terminal relative branch. It handles 32/64-bit MOV and arithmetic, register
immediates, LEA, sign and zero extending loads, comparisons, VXORPS and
VMOVD/Q. Supported register PUSH/POP, relative CALL and near RET use the
same preflight for the complete stack slot. The compiler emits an explicit
stack adjustment that leaves arithmetic flags intact. A loaded return PC
is a guest address and must pass dispatch checks before execution. The generated private x86 stream contains no raw guest addresses.
Each load or store uses an unused scratch GPR selected by the compiler.
Before execution the dispatcher resolves each effective address, validates
its full width and permissions and injects the host pointer into that
scratch slot. The original value is restored after execution. LEA uses
the computed guest value directly. An address dependent on an earlier
write starts a new region. Partial tails, misaligned accesses, pending GPU
writes, failed lookups and writes to executable pages take the precise
compatibility path before any instruction in the region executes.

FEX uses split NEON YMM storage and imports only missing inputs. Register
and flag values remain live across linked blocks. Only dirty outputs spill
to the authoritative thread at a boundary. Arithmetic flag reconstruction
matches Unicorn's resolution of undefined logical AF. TLS and x87 remain
in the owning context. The dispatcher handles guest INT3 directly. Private
traps used for FEX exits never signal the runtime. Other interrupts and
system calls use the existing checked handling.

Conditional branches select their successor through distinct private exit
PCs. At an invariant-address backward edge, up to eight block copies can
link directly inside FEX code with one fall-through exit per iteration.
Every branch remains conditional on the real guest flags. The trap PC
identifies the exact number of iterations. Other edges use a validated
successor cache in the dispatcher. A chain cannot cross a stop, budget or
deadline poll. Cancellation is observed between bounded chains.

Raw FEX did not update MXCSR on exceptional scalar operations. ARM64
helpers on the resident frame handle eligible register forms of VADDSS,
VMULSS, VDIVSS and FMA213 SS/SD. They preserve lane merging, clear high
lanes and update sticky bits. Non-default modes, exceptional division
and the destructive divide alias stay on the compatibility path. Helper
instructions, direct jump bookkeeping and runtime services are excluded
from the FEX instruction numerator.

Rebuild the checked FEX dependency in a fresh prefix for the corrected
VEX.128 ADDPS, SUBPS and MULPS forms, VSUBSS and the C4 register and
memory forms of VADDSS and VMULSS. The
checked prefix must also define `FEXCORE_CHECKED_VEX_DOUBLE_V1` for
VADDPD, VSUBPD, VMULPD, VADDSD, VSUBSD, VMULSD and VDIVSD. These
use VEX.vvvv for the left operand, merge scalar lanes from that register
and clear the destination YMM high half. Native lowering requires sticky
precision and bounded inputs. Double-precision guard exits can use the
same arithmetic as the reference on resident operands, including a
captured memory source. A declined operation retains the original
MXCSR and fault checks on the compatibility path.

## Startup instruction checks

Build the patched FEX prefix with `experiments/fex/build.sh`. Scoped
execution uses `FEXCORE_CHECKED_SCOPED_SS_V1` for register VDIVSS with
an aliased destination and routes signed dword VCVTSI2SS through the
checked conversion helper. The helper merges lanes from VEX.vvvv and
updates MXCSR precision under round-to-nearest. Older prefixes can
retain stale upper lanes in these forms.

```sh
cmake --build build --target startup_isa_test
ctest --test-dir build -R '^cpu[.]startup_(vectors|atomics)$' --output-on-failure
```

The tests assemble synthetic x86-64 programs and run them against both
Unicorn and checked continuous FEX. The vector test compares 52 cases
with a scalar oracle over 16 inputs each. It also checks narrow loads
at the page boundary and masked reads and writes across unmapped pages.
The atomic test interleaves four logical guest contexts over 32 rounds,
including stale compare-exchange attempts and a switch before consuming
ZF. It exercises serialized scheduling. Concurrent host threads require
separate synchronization tests.

Each group requires positive native instruction retirement. The totals
include setup, branches and result capture, so individual instructions
can still use checked fallback.

## Ahead-of-time experiment

[The AOT fork](https://github.com/nikitaclicks/FEX-AOT/tree/8456f86d0acb6d542adf6fce4ee30f48709cf785)
seeds executable and dependency code maps for the offline compiler. It
uses the FEX translation pipeline. Prebuilding a cache alone cannot improve
the instruction selection of an already hot block.

The native cache could be serialized in a standalone probe using a scoped
JIT write window. A single ADD and private terminator produced 8,216 bytes,
one block, one code page and three relocations. On Darwin, LoadCache
reserved a PROT_NONE destination. FinalizeCodePages faulted with SIGBUS
inside that mapping. The pinned [implementation](https://github.com/JackTYM/FEX/blob/f11af159d180c7f906b43c4fa3fd660f493ee18f/FEXCore/Source/Interface/Core/CodeCache.cpp#L819-L886)
omits Linux staging and publication on Apple and applies relocations to
the inaccessible target. Its loader also trusts file lengths. We do not
load native cache bytes. Safe reuse would need bounded parsing, trusted
code provenance, checked relocation and Darwin executable publication.

Instead the persisted file holds a SHA-256 compatibility key and at most
4,096 entry PCs. The key covers immutable executable mappings and contents,
compiler and fork version, CPU model and the fixed translation mode. The
file supplies hints only. Every PC is range checked and decoded again.
Cold scanning nominates VEX candidates. Later launches prioritize observed
entries. The precompiler emits ARM64 into process-local FEX buffers. The
runtime shares identical byte sequences across addresses and keeps guest
registers resident within each fragment. This is launch-time precompilation,
with no persistent native-code restore.

The AOT mode additionally walks pure register spans backwards,
eliminates fully overwritten register and flag writes, and avoids importing
an input for VXORPS with identical sources. No eliminated operation can
fault. An interior checkpoint or a short instruction budget rejects the
whole fragment, so intermediate results remain visible when needed. This
is a local optimization and does not enable cross-branch allocation.

## Reproducing the comparison

Configure an otherwise identical control build with PS5_FEXCORE disabled.
Run on an idle Apple Silicon host with the same power settings. Specify the
observed loading marker and dispatch range for the workload. The example
uses the recorded local workload. The benchmark tool never uses SSH.

```bash
common=(--image "$IMAGE" --shaders "$SHADERS" --load 1804 \
        --marker 88015,29619,27707 --skip 17 --frames 120 --dispatches 28000 31000)
export PS5_TCG_REGISTER_REUSE=1
python3 -B tools/fex_bench.py "${common[@]}" --build "$CONTROL" \
  --backend unicorn --output "$PRIVATE/control"
candidate=("${common[@]}" --reference "$PRIVATE/control" --build "$BUILD")
python3 -B tools/fex_bench.py "${candidate[@]}" \
  --backend fexcore --output "$PRIVATE/jit"
for phase in cold warm; do
  python3 -B tools/fex_bench.py "${candidate[@]}" --backend fexcore-aot \
    --plan "$PRIVATE/entries.plan" --output "$PRIVATE/$phase"
done
```

Use a new private directory for each series. The plan is published once
without overwriting an existing file. To train a different workload select
a fresh path. Keep the plan, captures and benchmark folders out of Git.

The existing unicorn_us timer measures the entire engine interval. FEX_FRAME
contains cumulative counters at each submission. The tool differences
these across the steady interval. Charged instructions exclude the separate
checked service RET shortcut. The FEX time fraction divides time around ExecuteThread by total run time.
It includes FEX dispatch, first-use compilation and the private exit. It
excludes external adapter work, scalar helpers and state transfers. The
fallback time fraction measures Unicorn resumes, including hooks. Other
time includes planning, preflight, helpers, state transfer and invalid
instruction correction. Native instruction coverage only counts guest
instructions translated into FEX blocks. Each compatibility resume is
counted separately. A mixed run increments the mixed-run counter once. The hit
fraction measures fragment reuse, not FEX internal lookup-cache hits.
First use includes compilation and execution. Thread time spans the full
submission interval including services. First frame time starts at the first
process monitor sample and includes launch qualification. Cold and warm
refer to the entry plan, not OS file caches.

### Host timing and contention

On macOS, `tools/fex_bench.py` stamps each completed host poll in
`load.jsonl` with `clock=CLOCK_MONOTONIC_RAW`. Its `monotonic_ns` field
uses the same clock as the live launcher's C++ `steady_clock`. Both
include system sleep. The separate `uptime_ns` field excludes sleep.
Scoring rejects a change of more than 20 ms in the difference between
those clocks relative to the first poll. This tolerance allows for
scheduling delays between the two reads. Live runs check the offset
again after process exit to cover the final wait. That clock read does
not count as a load sample.

Scoring requires increasing timestamps and at least one poll at or after
the loading frame's `resume_ns`. A contended poll at that boundary or
later invalidates the run. Polling can miss short bursts of activity.
The first retirement must be at or after the first poll. Older logs lack
the clock marker and may use a different epoch for host samples. Collect
fresh logs to score them with these checks. Input manifests are unchanged.

## Measuring checked instruction coverage

Use a scored Unicorn control with the same inputs. From the comparison
above, run this diagnostic separately from performance trials.

```bash
PS5_FEX_MULTIBLOCK=1 PS5_FEX_PROFIT=1 PS5_FEX_VEX_PROFILE=1 \
PS5_FEX_FAST_DISPATCH=1 PS5_FEX_TCG_SPANS=1 \
python3 -B tools/fex_bench.py "${candidate[@]}" --coverage-only \
  --backend fexcore --output "$PRIVATE/coverage"
```

The tool enables the continuous frontend and sets
`PS5_FEX_COVERAGE_AFTER` to the last warmup submission. After this boundary
the adapter disables profitability filtering, allows one charged guest
instruction per Unicorn resume and retries FEX. Precise polls invalidate
existing linked code at activation and reserve each instruction separately.
Set `PS5_FEX_PRECISE_POLLS=0` to retain block reservations. Ordinary runs
keep their previous accounting and fallback policy.

`coverage.csv` lists each frame's native and charged counts. The aggregate
in `coverage.json` divides total native retirements by all charged guest
instructions, including fallback and service charges. The report also
gives the lowest frame, the number of frames reaching 95%, and the shares
of engine time in FEX and Unicorn. The remainder includes adapter costs.
`fallback.csv` ranks exit reasons by elapsed resume time and includes guest
instruction volume. The optional profile splits unsupported primary and
0F opcodes into `FEX_OPCODES` and VEX forms into `FEX_VEX`. These runs
can make millions of transitions per frame. They never produce a gameplay
performance score.

## Fallback attribution

Each FEX engine emits cumulative `FEX_FALLBACK <sequence> <json>` records
alongside `FEX_FRAME` and a final `FEX_FALLBACK total <json>` before
`FEX_STATS`. Each `policy.reason` entry holds three integers in order,
Unicorn resumes, charged guest instructions and elapsed nanoseconds.
Absent keys have zero cost. The counters require no additional clock
reads, per-instruction hooks or additional guest address lookups.

The reason identifies the FEX exit that initiated the resume. It covers
all instructions executed during that resume, including compatible code
following the triggering instruction. It is **not an opcode histogram**.
The policy records how long the dispatcher allows compatibility execution.

* `normal` allows re-entry at the next eligible full hook.
* `repeat_pc` keeps the remainder of a quantum in Unicorn after a repeated
  fallback PC. This takes precedence when both limits apply.
* `exit_limit` does the same on the sixteenth distinct exit.

Resumes after an invalid instruction in a retained quantum inherit the
original reason and policy. Instruction counts use budget deltas including
invalid-instruction charges made after a resume. Time spans the same
Unicorn resume and hooks as `fallback_ns`. Corrections outside the resume,
FEX preflight and adapter transfers are outside this timer. A fault can
consume time with zero guest instructions.

| Reason | First condition that prevented FEX execution |
|---|---|
| vex_addss, vex_mulss, vex_divss, vex_fma213, vex_move, vex_xorps | Rejected VEX encoding families, including scalar FMA213 variants and common move opcodes |
| unsupported_vex, unsupported_0f, unsupported_lock, unsupported | No admitted instruction starting with other C4/C5, 0F, F0 or another leading byte, including page-truncated forms |
| code_fetch, mutable_code, changed_code | Missing executable span, writable code or failed source revalidation |
| cache_full, single_step | Fragment capacity reached or guest trap flag set |
| checkpoint, budget, poll | Block crosses a stop, remaining instruction budget or deadline poll |
| memory_read, memory_write | Full-width access could not obtain an authorized backing pointer |
| memory_gpu, memory_alignment | Pending GPU retirement or misaligned operand after pointer validation |
| fp_mode, fp_input | Unsupported MXCSR mode or scalar helper decline |

The benchmark checks cumulative monotonicity and reconciles the three
integer totals at every frame and shutdown before reporting. In
`gameplay.json`, `launch_fex_counters.fallback_reasons` contains totals
and `steady.fallback_reasons` contains per-frame means. Both include
fractions of fallback instructions and fallback time. The adjacent
`fallback.csv` ranks steady rows by time and adds percentages of all
charged instructions and all engine time. Legacy logs omit the breakdown.

## Primary dispatcher gameplay result

One lag-zero Release development pair on the local Apple M3 Pro, on AC
power with register reuse enabled. The Unicorn control used bb0c2053.
The JIT candidate used the same base with the primary dispatcher changes
before rebasing onto 922ecced. The measurements apply to that pair only.
The benchmark accepted 120 steady gameplay frames from 1821 through 1940.

| Engine | FPS | Mean frame ms | CPU median ms | CPU p95 ms | CPU p99 ms | GPU median ms | GPU p95 ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| Unicorn | 7.045 | 141.946 | 101.328 | 105.399 | 106.058 | 21.079 | 23.317 |
| FEX primary | 5.372 | 186.137 | 143.689 | 150.724 | 156.464 | 14.568 | 24.963 |

CPU median rose 41.8%. FEX translated **1.20%** of charged gameplay
instructions and accounted for **5.12%** of measured engine time. The
remaining cost was dominated by Unicorn resumes. The candidate missed
both the 90% coverage goal and the 25–35 ms CPU budget. No asynchronous
or repeated comparison was warranted. The rewritten AOT path was tested
for correctness only.

| Mean per steady frame | FEX primary |
|---|---:|
| Charged instructions | 24,436,053 |
| FEX instructions | 293,271 |
| Unicorn instructions | 24,123,838 |
| Scalar helpers / direct jumps | 16,276 / 2,668 |
| FEX calls / compatibility resumes | 174,148 / 70,403 |
| Engine runs / budget exits | 15,208 / 1,400 |
| Compatibility entry probes | 82,223 |
| Checked native loads / stores | 139,433 / 66,497 |
| Memory declines | 2,314 |
| Branches / cached successor hits | 38,052 / 186,214 |
| Fragment reuse | 99.9976% |
| First use including execution | 0.031 ms |
| FEX execution / Unicorn resumes | 7.33 / 111.46 ms |
| Remaining engine work | 24.29 ms |

The full launch recorded 433 directly chained iterations and peak child
RSS of 1,103,839,232 bytes. Cached successor hits include host dispatch.
Entry probes are separate from vector corrections. This run has no
isolated vector correction count, TLB time, compiler-only time or
control RSS. The remaining engine work includes preflight and state
transfers and cannot be attributed to memory alone.

All 1,940 frames matched the control on the compared counters including
dispatches. Inputs, stable guest summary and four available preloading
captures matched. All measured gameplay frames were nonblack. No raw
post-transition captures were available for pixel comparison.

The primary dispatcher averaged only 1.68 FEX instructions per call.
Preflight splits blocks when memory depends on earlier results. Repeated
unsupported exits then move long mixed regions into compatibility
execution. Even eliminating the entire cost outside Unicorn would leave
111.46 ms per frame at this distribution. The next change must allow
checked dynamic addressing and longer mixed blocks inside FEX.

## Historical results before the primary dispatcher rewrite

These numbers describe the original hook-based experiment at 0e946d23.

Apple M3 Pro, Release, automatic PGO, register reuse requested, headless
audio, lag zero. Control bb0c2053 and the experimental adapter used the
same local game image, shader index and input. Each row is one development
run with 120 frames after loading. Frame 1804 began the transition. The
scored window was 1821–1940 inclusive. All times below are milliseconds
unless marked otherwise.

| Mode | CPU median | p95 | p99 | GPU median / p95 | Mean frame | FPS |
|---|---:|---:|---:|---:|---:|---:|
| Optimized Unicorn | 101.328 | 105.399 | 106.058 | 21.079 / 23.317 | 141.946 | 7.04 |
| FEX JIT hybrid | 109.510 | 112.435 | 117.220 | 18.533 / 23.801 | 152.962 | 6.54 |
| FEX AOT cold | 109.316 | 114.418 | 118.480 | 18.944 / 23.686 | 153.191 | 6.53 |
| FEX AOT warm | 108.562 | 115.681 | 117.218 | 19.072 / 23.986 | 152.635 | 6.55 |

| Mode | First retirement (s) | Preparation | Precompiled fragments | Native FEX share | Precompiled share of all instructions | FEX time per frame | Residual per frame |
|---|---:|---:|---:|---:|---:|---:|---:|
| Optimized Unicorn | 101.056 | — | — | 0% | 0% | — | — |
| FEX JIT hybrid | 102.197 | — | 0 | 0.4988% | 0% | 7.117 | 101.315 |
| FEX AOT cold | 85.287 | 5.561 | 173 | 0.4988% | 0.4942% | 6.859 | 101.911 |
| FEX AOT warm | 99.681 | 1.837 | 376 | 0.4988% | 0.4988% | 6.974 | 101.287 |

Preparation includes discovery, profile validation and CompileRIP. The
warm run read 1,526 PCs from 12,240 bytes. Persisted native code size was
zero. Warm AOT used precompiled fragments for all 121,896 native guest
instructions per frame. First-use time in its steady window was zero.
None of the three variants eliminated the need for fallback in any of the
15,208 engine runs per frame. About 24.31 million of 24.44 million charged
instructions remained outside FEX. Each hybrid averaged about 960,082
instruction callbacks, 1,400 budget exits and 121,892 FEX entries per
frame. Native and residual times are means of disjoint measured intervals,
so they need not sum to the CPU median.

The 32 ms target was missed. Warm AOT still spent 101.29 ms per frame
outside its native fragments. A faster compiler cannot remove that cost.
The present register-only grammar executes about one instruction per
FEX entry. Avoiding those frequent transfers and moving checked memory
accesses and control flow into longer regions are the main priorities.

All scored runs matched across 1,940 frame records for dispatches, checked
returns, queue slot, tickets and nonblack pixel counts. The stable guest
summary matched. All four supplied capture points (1, 21, 962 and 963)
matched byte for byte. No post-load RGBA sample was available. No measured
window had a new shader request or sampled contention. One prior JIT run
was excluded by the process gate. A sleeping zero-CPU scoped process was
subsequently distinguished from a renderer. Background activity occurred
outside the scored windows. A control CPU spike 1.31 seconds before loading
was outside the final load-through-gameplay gate. The control started on
AC and the experimental runs reported battery at launch. The Mac switched
power sources during the series with low power mode off. First retirement
includes qualification and is particularly sensitive to those differences.
These are development observations. The small differences between hybrids
do not establish a speedup. Slower candidates were not advanced to repeated
alternating comparisons or asynchronous validation. Unicorn remains the
production choice.

## Ranked ARM64 execution candidates

1. **Checked addressing inside FEX IR.** Lower dependent effective addresses
   to guarded host pointers with width, protection, mapping generation and
   pending GPU checks. Side exits must identify the first unexecuted PC.
   Measure lookup time, misses and invalidations separately.
2. **Whole mixed blocks.** Identify the first unsupported instruction on
   hot paths and extend lowering around it. Keep exact accounting at block
   entries and split at deadlines, stops and short budgets.
3. **Native successor links.** Extend the bounded self-loop mechanism to
   validated forward and backward edges. Invalidate both incoming and
   outgoing edges when executable bytes change.
4. **Persistent registers.** Carry live mappings and lazy flags through
   those native edges. Spill only dirty state at an observable exit.
5. **AVX and FMA.** Move scalar helpers into generated code once rounding,
   flags, aliases, NaNs, signed zeros and lane behavior match the reference.
6. **Coverage and cost.** Rank changes by reduced fallback time per frame.
   Report the FEX instruction share and timed engine share separately.
   A high cache hit rate alone says little about either measure.

### In-memory region diagnostic

For an isolated diagnostic build, add `-DPS5_FEX_REPLAY=ON`. Set
`PS5_FEX_REPLAY_AFTER` to the sequence immediately preceding a representative
steady frame and launch the FEX JIT workload. The diagnostic ranks quantum
entry PCs by instructions in budget-exhausting runs during that frame. On
the next frame it tries the hottest matching entry using up to 1,024 guest
instructions and 32 ordinary mapped pages, skipping pending GPU writes.
A missing, faulting or service-crossing region may yield no measurement.

The `FEX_REPLAY` summary covers a warmup and 21 alternating samples in
private engines, with GPR, YMM, flags, MXCSR, FS/GS bases and all copied
writable pages compared after every pair. Timings exclude register and page
reset. No guest bytes are persisted by the replay. This does not reproduce
x87 state or OS scheduling. Diagnostic logs cannot qualify as gameplay
timings. Use a separate build with replay disabled for acceptance runs.

### Private collector compatibility

The prebuilt SMEM wrapper calls virtual methods on `cpu::Engine`. The
original method order through `cancel()` is preserved. If the wrapper was
compiled while `checkpoint_state()` preceded `memory()`, rebuild it against
the current headers. Rebuild the runtime after changing the wrapper.
Before timing, build `dynamic_vertex_capture_engine_test` and run
`ctest -R '^runtime\.dynamic_vertex_capture_engine$' --output-on-failure`
from the build directory configured with `PS5_PRIVATE_SMEM_COLLECTOR`.
A mismatched wrapper can fail before the first frame is submitted.

## Checked runtime experiments

To reproduce the automatic primary JIT with an explicit selector, use `PS5_FEX_CONTINUOUS=1 PS5_FEX_PRIMARY=1` and `--experimental-fexcore`.
This enables `PS5_FEX_MULTIBLOCK`, `PS5_FEX_PREFIX_POLLS` and the switches
below except `PS5_FEX_LARGE_REGIONS`. It leaves the TCG configuration unchanged.

Set any switch to `0` to disable it, or set `PS5_FEX_PRIMARY_DEFAULTS=0` to
disable the launch preset. Explicit settings take precedence.
Disabling prefix polls restores precise instruction polls and disables fast
interior guards. Restart after changing translation settings. The preset does
not apply to AOT, coverage, retained execution or standalone CPU tests.

| Switch | Effect |
|---|---|
| `PS5_FEX_FUSE_TEST` | Opt in before launch to ARM64 ANDS for checked 32/64-bit memory TEST with immediate masks and CMP with lazy parity reuse for nonconstant self-tests. Unset or use `0` for baseline. `FEX_FUSE_TEST` logs the first translation of each form per process. |
| `PS5_FEX_RETAIN_FLAGS` | Opt in to sharing the lazy parity value when clearing auxiliary carry. Fast guards can pass one raw value for both flags and restore both on exit. Unset or use `0` for the baseline. `FEX_SHARED_FLAG_GUARDS` counts translations, including recompilations. |
| `PS5_FEX_FAST_GUARDS` | Keep eligible register and flag values live across interior polls. Materialize snapshots on exit. |
| `PS5_FEX_BUDGETREG` | Reserve x24 across dispatch and refund the unused suffix on precise exits. Limit guard inputs to leave a spill register. |
| `PS5_FEX_RANGE_REUSE` | Reuse validated spans within a block while address inputs and permissions remain valid. |
| `PS5_FEX_ALIGN_LOADS`, `PS5_FEX_ALIGN_STORES` | Select ordered aligned scalar accesses and retain fences on unaligned addresses. |
| `PS5_FEX_LARGE_REGIONS`, `PS5_FEX_LINK_REGIONS` | Raise the checked decoder cap to 128 instructions or expose bounded secondary entries for linking. |
| `PS5_FEX_VECTOR_HINTS`, `PS5_FEX_DIRTY_GPRS` | Predict vector imports from the paused context and export changed integer values. |
| `PS5_FEX_FP_HELPER` | Handle eligible FP input exits on resident state. Count host completions separately from translated instructions. |
| `PS5_FEX_JUMPMEM` | Cache immutable destination page proofs. Cold host completions share the historical direct_jumps counter. |

After successful admission, a static ARM64 owner with resident Unicorn
dispatch keeps general registers and live YMM lanes in FEX across
same-thread exits. This works with the instruction guard on or off.
The reference path still requires the guard for residency. In fixtures
and ordinary FEX builds, `PS5_FEX_LAZY_STATE=1` selects deferred transfers
for primary continuous execution. Unset it or use `0` for an eager control.

RIP, RSP, EFLAGS and MXCSR stay synchronized for checked returns and FP
mode checks. Runtime writes to RAX, R11 and live scalar result lanes
update the pending bank. Context saves, thread changes and fallback to
Unicorn materialize it first.
The `FEX_LAZY_STATE` diagnostic counts reused imports and bank spills.
With detailed timing, `ARM_BANKS` reports the frame number and cumulative
GPR imports, GPR exports, YMM imports, YMM exports, resumes and spills.
Counts include individual registers copied by batch transfers, RSP-only
exports and final spills. A resume may still import missing vector lanes.

The separate `PS5_FEX_ADMIT=1` experiment requires prefix polls and a fresh
FEX build. It is off by default. For blocks of 2–64 instructions, a full
budget with no checkpoint in the block clears the cut mask. Short budgets
and in-block checkpoints use the same native body up to the earliest cut.
Each interior poll still reads cancellation. Fast guards combine that byte
and the shifted cut mask in one branch without changing host flags.
Longer blocks retain numeric cuts. Set `PS5_FEX_ADMIT=0` to restore numeric
cuts everywhere. Look for `FEX_ADMIT 1` at startup to confirm activation.

An independent experiment, `PS5_FEX_VECTOR_BOUNDS=1`, packs the low words
of register VADDSS, VMULSS and scalar single-precision FMA inputs into one
integer SIMD bounds test. Build a fresh FEX prefix first with
`PS5_FEX_BUILD_VECTOR_BOUNDS=1 experiments/fex/build.sh "$PREFIX"`.
Ordinary builds omit the experimental lowering.
The sign-free magnitude must be zero or in the same half-open interval
as the scalar check. Duplicating the low pair excludes unused upper lanes.
FMA also checks the old destination. Each operation retains its original
poll, exit and result handling, including when registers alias. No loads or
stores move across iterations. Leave the option unset or set it to `0` to
use scalar checks. Restart the process when switching modes.

With the updated FEX build, set `PS5_FEX_DIRECT_PAGE=1` to try separate
last-page translations for RSP-based operands and other data in continuous
execution. This experiment defaults to off, including under the launch
preset. Set it to `0` and restart to restore ordinary probes. Each mirror
holds a raw TLB tag and an address adjustment, never guest data. Hits
check the full 4 KiB guest page, permissions and width or natural alignment.
Misses probe the ordinary TLB and retain its precise fault path. Both
tags reset before every dispatch, including after protection changes,
GPU fences and refills. The same ordered memory operations run on either
path. The `FEX_DIRECT_PAGE` line counts translated sites, not runtime hits.

While GPU writes are pending, primary execution evicts overlapping data
pages and denies native refills until publication. Unrelated pages stay
eligible for native execution. The existing Unicorn hooks still determine
exact overlap, virtual ticket behavior and synchronization. This safety
policy has a separate opt-out, `PS5_FEX_GPU_PAGES=0`, which returns the
entire pending interval to the reference engine.

Use `PS5_FEX_TIMING=0` in continuous primary execution to omit the
per-run engine clock as well as dispatch, ExecuteThread, first-use and
fallback clocks. Their zero values and any derived residuals or shares
are unavailable for scoring. `FEX_TIMING counters_only` announces the
mode and `FEX_TIMING_SKIPPED_RUNS N` reports completed runs at shutdown.
The outer gameplay CPU timer (`RT_FRAME.unicorn_us`), thread CPU time,
compilation timing, deadline polling and aggregate counts remain active.
Use the default detailed timing for ExecuteThread comparisons, including
cold code.

For continuous FEX with detailed timing, set `PS5_FEX_PROFILE_REFILLS=1`
to emit `FEX_LOOKUP sequence probes ns`. The benchmark reports per-frame
means as `lookup_probes` and `lookup_ns`. Each probe times one host data
lookup after the checked refill guards, including unsuccessful lookups.
`checked_refills` counts successes only. The clock excludes native TLB
checks, side exits, retry decisions and reentry. Its intervals already
contribute to dispatch time. Clock overhead, thread scheduling and tick
resolution can distort short probes. Use separate diagnostic runs and
leave this option off for performance comparisons.

Set `PS5_FEX_CHECKED_PLAN` to a private file to train on recurring guest
entries. A compatible launch recompiles selected guest PCs after checking
executable mappings, host and translation settings. Keep profiles out of
source control. Generated code embeds process-local addresses for run
state, memory and the dispatcher. Reusing those bytes would require
relocation records and validation for every binding.

## ARM64 code attribution on Apple silicon

Use a fresh diagnostic prefix. The default build omits the patch. Switching
between patched trees requires separate prefixes. Configure the application
as above with this FEX_ROOT. Use checked guest execution for guest addresses.
The private transformed-x86 adapter reports its own compiler inputs.

```sh
PS5_FEX_BUILD_CODE_MAP=1 experiments/fex/build.sh "$PREFIX"
# After linking the diagnostic application, use a new private directory.
umask 077
mkdir "$RUN"
xcrun xctrace record --template 'CPU Counters' --no-prompt \
  --env "PS5_FEX_CODE_MAP=$RUN/map.tsv" --output "$RUN/cpu.trace" \
  --launch -- "$APP" "$@"
for table in time-profile CounterMetricAggregatedForProcess; do
  xcrun xctrace export --input "$RUN/cpu.trace" \
    --xpath "/trace-toc/run[1]/data/table[@schema='$table']" > "$RUN/$table.xml"
done
python3 tools/fex_attribution.py "$RUN/map.tsv" "$RUN/time-profile.xml" \
  --counters "$RUN/CounterMetricAggregatedForProcess.xml" > "$RUN/hot.json"
```

Use absolute paths and the same invocation for both exports and the map.
PID matching alone cannot detect a reused PID. Keep all outputs private.
A missing or empty environment variable disables recording. An existing
file is never replaced. Discard runs with open or incomplete-output warnings.
File output and Instruments perturb execution. Keep these diagnostics
separate from timing comparisons and follow the shared host lease.

The first TSV line is `fex-map-v1` and the decimal PID. Following rows give
hex executable start, exclusive end, guest compilation entry and emitter name.
One entry can cover multiple guest blocks. The map omits the JIT header,
tail and link records. The report counts leaf samples across the process.
Unmapped and missing PCs remain in the denominator. Multiple matching ranges
count as ambiguous. Sort by region for hot loops and inspect the exact IR
names in `hot`. Categories group emitter names heuristically. For example,
memory operations can access runtime metadata. Samples do not count taken
edges or guest instructions.

The M3 Pro CPU Counters template supplies statistical time samples and
separate process metrics. The optional counters argument reports unweighted
means in export column order over precise buckets only. Consult the trace
in Instruments for the selected configuration, units and labels. These
process metrics cannot be assigned to individual sampled instructions.
For time-only analysis omit the counters argument and use a time-profile
export. No Processor Trace support is required.

### Dynamic service timing

Set `PS5_SERVICE_PROFILE=1` to emit diagnostic stderr rows for successful
dynamic imports on either backend. Leave unset for comparisons. Join
`SERVICE_ID` to `SERVICE_PROFILE` by hexadecimal trap PC within one session.
Identity includes the loader symbol, import service enum and operation.
Counts and nanoseconds accumulate until the dispatch scope exits, including
warmup. Total time starts after import lookup, includes validation and return,
and excludes guest execution to the next trap. Register time counts explicit
scalar and double argument reads, result writes and RAX publication at the
runtime boundary. Return time includes dispatch and any engine-internal
synchronization. Both are subsets of total time. `checked` counts successful
checked RET shortcuts. Timer overhead is included in totals.

Set `PS5_SERVICE_INDEX=1` to index the live ordinary service drain when
dynamic AGC and fast service returns are enabled. Unset it for linear lookup.
A trap PC selects the first matching allowlist entry and its ordinary import,
if present. Dedicated handlers and declined calls still go through the full
checkpoint. The same live validation, register writes, checked RET and engine
fallback run in both modes. No service timing is required to use the index.
With profiling also enabled, `SERVICE_INDEX_ACTIVE` marks the first successful
indexed dynamic call in the session.

See the [private N0 diagnostic](fex-n0.md) for ordered block traces and function ranking.

### Profile-guided checked regions

Use `PS5_FEX_BUILD_HOT_REGIONS=1 experiments/fex/build.sh "$PREFIX"` in a
fresh prefix and rebuild the adapter against its matching headers. Default
builds omit the entire patch and ignore these runtime settings. Both training and consumption are off by default. Use continuous
checked FEX with multiblock and either precise or prefix polling. Keep the
same guest layout for both runs.

1. Set `PS5_FEX_TRAIN_EDGES=1` for a separate diagnostic run. The adapter
   reports the more frequent destination of each observed direct Jcc or JMP
   at engine destruction. Training adds native counters and takes precedence
   over profile input. Exclude it from timings.
2. Extract the private profile with
   `awk '/^FEX_EDGE / {print $2, $3, $4, $5}' run.log > edges.txt`.
   Each row contains the branch instruction PC and destination in hex
   without prefixes, then hits and total in decimal, separated by single
   spaces. Keep profiles and logs out of source control.
3. Unset training and set `PS5_FEX_HOT_REGIONS=/absolute/path/to/edges.txt`
   before creating the engine. For diagnostics only, `PS5_FEX_HOT_VERBOSE=1`
   logs matching hints. Unset both variables for the control.

The adapter accepts a regular file up to 6 MiB and 65,536 rows. Malformed
input disables selection. Conflicting hot destinations disable that PC.
A candidate needs at least 32 hits and 90% of observations. These are
experimental thresholds. The decoder checks the current literal branch,
forward direction and entry page before adding a successor. An unprofiled
root keeps the ordinary graph. A selected root extends only along matching
edges within the existing instruction cap. A cold exit uses the ordinary
linker. The root can still receive a loop backedge.

Private successors keep their full checked block starts but have no external
prologue or lookup entry, even with `PS5_FEX_LINK_REGIONS=1`. External
callers use ordinary translations, compiled lazily if needed. The enclosing
translation owns the private code and its page dependencies. Normal text
invalidation retires it together with links to the root. Hints contain no
native addresses or executable bytes. Replacing the profile takes effect
on the next engine construction.

### Profiling backward branches in a steady window

Use the hot-region training build above. In an unscored continuous run with
CPU frame reports enabled, set `PS5_FEX_TRAIN_EDGES=1`,
`PS5_FEX_LOOP_AFTER=1820` and `PS5_FEX_LOOP_THROUGH=1940` to isolate frames
1821 through 1940. Choose boundaries from the validated replay. Both must
produce frame reports. Keep the log private and let the engine shut down
normally. Analyze one engine per log.

```sh
python3 tools/fex_loops.py run.log --after 1820 --through 1940 > private-loops.csv
```

The adapter copies both direct branch counters at each boundary. New sites
start at zero. On shutdown each active site emits `FEX_ARMS` with hexadecimal
branch, taken and fallthrough addresses followed by decimal counts for the
two arms. A direct JMP uses the target for both addresses. `FEX_WINDOW`
records the requested boundaries, row count and completion status.
Missing frames, counter regression, site conflicts, exhausted counter
capacity or text replacement during the window invalidate the profile.
Ordinary whole-run `FEX_EDGE` records remain available for trace selection.

The CSV ranks observed direct backward transfers including self-jumps and
infrequent taken arms. Indirect jumps, fallback execution and uninstrumented
branches are outside its scope. A backward transfer can be a tail jump.
Confirm the decoded control flow and check loop-carried values, overlapping
memory, arithmetic exceptions and every possible polling exit before
proposing a transformation. Counts alone establish neither execution time
nor independence between iterations.

For a bounded run without frame reports, set `PS5_FEX_LOOP_TOTAL=1`
alongside training. This overrides the boundary variables. Run
`python3 tools/fex_loops.py run.log --total` to read the separate
`FEX_LOOP_TOTAL` trailer. The rate column stays empty. These counts span
the entire engine lifetime. Verify successful termination at the intended
submission separately before interpreting startup results.

### Checked byte addition loops

`PS5_FEX_BYTE_ADD=1` opts primary continuous FEX into a native helper for
a counted loop with signed dword index, two zero-extended byte inputs,
modulo-256 addition and one output. Leave it unset or use `0` for the
ordinary path. Edge training disables this helper. At shutdown
`FEX_BYTE_ADD chunks=N` counts completed groups of 16 iterations.
These instructions count toward native retirement and adapter time.
They execute outside the timed FEX ExecuteThread call.

The decoder compares the entire instruction pattern on one immutable
page, including both branch destinations and repeated uses of the same
index. The five frame offsets are independent. A dispatch in the middle
can run the remaining instructions through ordinary checked FEX before
trying a group at the header. No entry addresses or profile hints are
trusted. The final signed comparison and short tail still run normally.

Each group needs 304 available instructions before the next deadline poll.
A stop or service inside the loop excludes it. With the guest paused on
one owner and no pending GPU work, the helper validates ordinary pages,
frame slots, signed bounds and address arithmetic before any write.
The destination must be disjoint from both input spans. None of the
three spans may touch the frame slots. Input spans may overlap each other.
A later group reads memory again, preserving dependencies between groups.

NEON byte addition wraps just like the masked dword sum. Each guest
instruction keeps its cancellation read. On cancellation the helper commits
only the completed prefix, including a partially executed iteration's
registers, flags, byte store, index and next instruction. The raw Unicorn
test compares all 305 boundaries for three different initial states.

### Per-frame gameplay export

After scoring and reference comparisons, `tools/fex_bench.py` writes
`frames.csv` in the private run directory. Use it alongside the successful
`gameplay.json` and the matching inputs and context. The first measured row
uses the final warmup frame as its predecessor. `frame_ns` is the change in
the later of GPU retirement and guest return, matching the FPS window.
The `*_us` columns retain the live phase units. A blank optional phase was
unavailable. `unicorn_us` is the CPU interval for either backend.

FEX rows also contain successive differences of cumulative frame counters,
including compilation and lookup metrics where available. `primary_dispatch_ns`
includes adapter and helper work around `fex_ns`. Their difference is not a
standalone helper timer. `compile_ns` is nested in FEX calls and
`first_use_ns` includes execution of calls that compiled code. Do not sum
overlapping columns. Unicorn rows omit the FEX columns. Coverage-only runs
skip this export. Exclude instrumented diagnostics from timing comparisons.

### Restored primary FEX experiments

Use a fresh process and the integrated FEXCore prefix. The live launcher
expands `PS5_FEX_GOAL30=1` only with primary continuous JIT defaults.
The ordinary preset is unchanged. AOT, coverage and
`PS5_FEX_PRIMARY_DEFAULTS=0` do not expand this preset. Standalone CPU
tests set individual options directly. An explicit value takes precedence,
including `0` to disable one experiment. Set the preset to `0` and unset
all fourteen overrides to run the original configuration.

| Options (each prefixed with `PS5_FEX_`) | Dependencies and effect |
|---|---|
| ENTRY_FAST, SINGLE_ENTRY, ENTRY_LOCAL, CHECKPAGE | Compact entry reservations. The latter three extend ENTRY_FAST with singleton entries, local accounting and a page filter for exact stop checks. |
| GUARDLIT, FASTCUT | Fast prefix guards with a shared run literal and per-dispatch cancellation pointer. Keep ADMIT off. |
| REGCUT, CUTMASK | REGCUT needs FASTCUT and BUDGETREG. CUTMASK extends REGCUT for short blocks. |
| RAM_INLINE, RAM_LIVE, ADJACENT | Inline checked RAM probes. RAM_LIVE and ADJACENT build on RAM_INLINE for live values and nearby checked accesses. |
| COLD_UNALIGNED | Move unaligned handling out of eligible aligned load/store paths. |
| VECTOR_PROOFS | Reuse vector checks and dirty updates within a block under primary prefix polling. |
| INLINE_DIVSS | Translate eligible scalar memory divisions with FP_HELPER enabled. |

For matched runs start with a clean FEX environment and the same signed
Release binary, guest, frame window and launch arguments. Include
`--execute-launch --experimental-fexcore` on the live JIT route. Keep the
same workload-specific verification and contention checks for both arms.

```sh
export PS5_FEX_CONTINUOUS=1 PS5_FEX_PRIMARY=1 PS5_FEX_PRIMARY_DEFAULTS=1
export PS5_FEX_TIMING=1 PS5_FEX_ADMIT=0 PS5_FEX_COVERAGE=0
# Set to 0 for control, 1 for candidate, before starting each process.
export PS5_FEX_GOAL30=1
```

Leave checked plans and training unset for this comparison. Checked plan
identity v2 includes all fourteen options and separate BYTE_ADD and
VECTOR_BOUNDS bits. Existing plans are rejected without overwriting them.

Run `python3 tools/fex_goal30.py control.stderr candidate.stderr` on the two
complete FEX logs. It requires compiled guests and all fourteen markers only
on the candidate. RAM_INLINE, RAM_LIVE and both VECTOR_PROOFS counts must
be positive. These are translation counts. Other markers indicate selected
settings or emitter paths. They cannot establish dynamic coverage or
correctness. Use the focused differentials and compare real verified frames
1821–1940 at zero lag. Report per-frame ExecuteThread time including cold
work, with the number at or below 30 ms. Never add overlapping cold time.

### Optional compact entry follow-up

Set `PS5_FEX_BUILD_ENTRYPAIR30=1` when running `experiments/fex/build.sh`
with a fresh prefix. Rebuild the adapter against those headers. This changes
the checked state layout only in that prefix. The restored preset leaves
both experiments off. Use the same binary with the restored preset active
on **both** sides of a follow-up comparison.

* `PS5_FEX_PAIR_ENTRY=1` loads the checkpoint mask and cancellation pointer
  with one LDP for page-filtered entries. The acquire load of the current
  cancellation byte still executes on every entry.
* `PS5_FEX_SHORT_ENTRY=1` subtracts the reservation directly in x24 on
  page-filtered register-budget entries for singletons and CUTMASK blocks
  of 2–33 instructions. A page hit takes an out-of-line exact stop and
  service test. Both paths retain the full reservation for prefix handling.

Set both switches to `0` for the follow-up control. Checked plans record
SHORT_ENTRY and PAIR_ENTRY in bits 37 and 38 respectively. Run
`cpu.continuous_fex_entrypair30` for isolated activation, accounting,
cancellation, collision and plan tests. In matched launch logs require
`FEX_SHORT_ENTRY 1` and `FEX_PAIR_ENTRY 1` only in the enabled arm.
These lines report code generation. Keep the original ExecuteThread
measurement including compilation and use separate verified runs for
performance conclusions.

### Optional checked TLB lowering

Build a separate FEX prefix with `PS5_FEX_BUILD_FAST_TLB=1`. Use the same
linked executable in both arms with `PS5_FEX_RAM_INLINE=1`, and change
only `PS5_FEX_FAST_TLB` from `0` to `1` between launches. Neither switch
for FAST_TLB is enabled by the restored preset. Restart after changing
the policy. Effective activation uses bit 39 of the checked plan.

The first translation attempt for an enabled inline probe writes
`FEX_FAST_TLB 1`. It does not measure dynamic hits. Require positive
`FEX_RAM_INLINE` translation counts in both arms. Hold direct-page,
byte helper and all other options fixed. Compare charged and native
instructions, calls, fallbacks and helper work alongside ExecuteThread
time. The byte helper runs outside that timer.

On ARM64 the candidate prepares the expected page and permissions
independently of the paired load. For naturally aligned accesses without
a page mirror, low address bits join the mismatch before the miss branch.
Mirrors retain the early alignment exit and compute the offset after
refill. Unaligned accesses retain the original page-crossing test.

### Sharing the cancellation address

Build a fresh FEX prefix with `PS5_FEX_BUILD_POLL_SHARE=1`. Run the primary
continuous JIT with `PS5_FEX_GOAL30=1` and explicitly set
`PS5_FEX_POLL_SHARE=1`. Use `0` for the control. The preset alone leaves
sharing disabled. The option requires prefix polls, fast guards, literal
guards and FastCut. Active sharing uses checked-plan bit 40.

Eligible guards in one straight-line IR block share an SSA value for the
address of the cancellation byte. Each guard still reads the byte with
LDARB. Branches, block entries and high register pressure end reuse.
No host register is reserved. At teardown, `FEX_POLL_SHARE N` counts
translated guards that reused an address, excluding each initial load.
The count does not measure dynamic executions or allocator spills.

### Optional checked block optimizations

For each switch below, build a fresh prefix with the corresponding
`PS5_FEX_BUILD_<NAME>=1` and set `PS5_FEX_<NAME>=1` at launch. The primary
continuous JIT with `PS5_FEX_GOAL30=1` supplies the underlying guard and
memory settings. These switches remain off unless explicitly selected.
Compare with runtime value `0` on the same binary. A positive teardown
`FEX_<NAME> N` counts eligible translated sites, not dynamic executions.
Each switch has its own checked-plan key bit.

* `BLOCK_BUDGET` (41) requires REGCUT and BUDGETREG. Checked blocks
  already reserve their whole charge. This folds the entered-block count
  into that reservation in x24 as 4096 × entries + remaining. The signed
  12-bit remainder covers a 1024-instruction run and a short reservation
  down to −128. The upper 32 bits remain available for CUTMASK. Rejected
  entries undo both changes. Admitted faults and guard exits refund only
  the unused suffix. The dispatcher unpacks after restoring the mask bias.
  Cancellation still uses a fresh acquire at every instruction.
* `REGION_POLL` (42) combines the cancellation byte and eligible CUTMASK
  suffix bits into one branch for suffixes 1 through 31. It retains every
  acquire and keeps the exact test for suffix 32.
* `VALIDATED_RANGE` (43) extends short-lived memory proofs to deeper
  reuse and descending fields. Crossings of a 4 KiB guest page return to
  the normal probe. DIRECT_PAGE can be controlled independently.
* `LAZY_FLAGS` (44) lets eligible guard and memory exits recover raw
  parity and auxiliary carry inputs from restored guest registers. The
  snapshot retains ordinary values where the source cannot be proven.
* `REGION_REGS` (45) preserves proven fixed GPR mappings on fallthrough
  through eligible checked guards and TLB probes. The site count tracks
  reuse of the selected destination when several stores share a value.

### ARM64 block profiling on Apple silicon

Use a separate Release build directory with `-DPS5_FEX_BUILD_BLOCK_PROFILE=ON`.
With automatic FEX provisioning this selects a separate library cache key.
For an explicit FEX_ROOT, build a fresh prefix with
`PS5_FEX_BUILD_BLOCK_PROFILE=1 experiments/fex/build.sh "$PREFIX"` as well.
The default build excludes the block patch and compiles out frame signposts.
The diagnostic library uses v2 instead of the older CODE_MAP output.
Even if collection is off, keep the diagnostic build out of performance comparisons.

Use a private, previously unused map path with umask 077. Set
`PS5_FEX_BLOCK_MAP=$RUN/blocks.tsv` on the emulator process and enable
detailed FEX timing. Retain normal gameplay qualification, workload identity,
zero frame lag, input, warm shaders and contention checks. Record Time Profiler
and Points of Interest together in Instruments for that launch, retaining the
emulator stderr log. The map contains private generated code and addresses.
Never publish it, the disassembly, the trace or the gameplay log.

For the 1821–1940 window record trace-relative nanoseconds at the two
`org.ps5.fex` events named `FEX frame end` for 1820 and 1940. Identify the
guest execution thread in Instruments. Use the same trace's thread ID, PID
and times, never wall time or mach ticks. Export only a single run.
Use Python with Capstone 5 installed for offline AArch64 decoding.

```sh
xcrun xctrace export --input "$RUN/cpu.trace" \
  --xpath '/trace-toc/run[1]/data/table[@schema="time-profile"]' > "$RUN/profile.xml"
python3 -B tools/fex_block_profile.py "$RUN/blocks.tsv" "$RUN/profile.xml" "$RUN/stderr.log" \
  --tid "$GUEST_TID" --begin-ns "$END_1820_NS" --end-ns "$END_1940_NS" \
  --top 20 > "$RUN/hot-blocks.json"
```

The analyzer checks frame continuity, live completion, timing and lag. It
cannot verify the external trace selection or replace the benchmark gates.
Reject incomplete captures, mismatched launches and Instruments data loss.
Sample weights come from running thread leaves in the half-open interval.
Unknown PCs, non-JIT code and reused addresses remain unassigned. Estimated
on-CPU milliseconds per frame and inclusive FEX elapsed milliseconds measure
different quantities. Do not normalize one to force agreement with the other.
A 25% category reduction is a sensitivity scenario, not a projected gain.

Each region has a guest entry, host base and publication number in map
order. Recompiling at the same base produces a separate listing. Samples
covered by more than one publication remain ambiguous. The private JSON
also contains addresses and disassembly. Share only sanitized aggregates.

`BlockEntry` can include a deferred branch from the previous block and
suspend checks. It measures an emission range, not just the prologue.
Positive block IDs are FEX IR
block IDs plus one, not guest addresses. Zero groups shared exit paths.
Listings capture publication-time ARM64 bytes before runtime link edits.
Emitter categories are heuristic and a sample can land after the causal
instruction. Inspect the raw IR names. Sampling misses cold blocks and
does not count invocations. This mode inserts no timers or counters in
translated guest instructions. Recheck proposed changes with profiling
compiled out. Compare normal builds with the same compiler and build settings.

### Optional guard specialization

Build a fresh prefix with `PS5_FEX_BUILD_CHEAP_GUARDS=1`. To select this
lowering set `PS5_FEX_CHEAP_GUARDS=1` with primary continuous execution,
prefix polls, fast guards, FASTCUT, BUDGETREG and REGCUT. The default is
off. The option occupies checked-plan bit 46.

For eligible runs of straight-line register operations the JIT emits two
versions after register allocation. The full reservation path still checks
the current cancellation byte with acquire ordering at each guard. A cut
takes the ordinary path with exact interior exits and refunds. Unknown
operations end the run. Extra generated code can increase compilation and
instruction-cache costs. Run `cpu.cheap_guards` before measuring.

`FEX_CHEAP_GUARDS N` counts specialized guard sites at translation time.
Zero means the switch was requested but no sites qualified. With the
switch off the marker is absent. Use a fresh process for each setting.

### Optional reuse of proven memory addresses

Build a fresh prefix with `PS5_FEX_BUILD_CHEAP_MEMORY=1`. Enable
`PS5_FEX_CHEAP_MEMORY=1` and `PS5_FEX_RAM_INLINE=1` in a new primary
continuous process. The default is off. The V2 capability uses checked-plan
bit 49. Rebuild older prefixes and regenerate enabled plans from bit 47.

The translator remembers up to four successful inline probes on the
same straight-line path. A later access can use a translated pointer plus
a constant offset when its address inputs match and one probe covers
every byte with sufficient permissions and alignment. This emits no new
validation branch. A write cannot use a read proof. The ordered guest
load or store still executes. Guest entry and slow guard exits prevent
reuse across dispatches, including retries after remaps or GPU fences.

Unproven accesses use the usual checked path. `PS5_FEX_ADJACENT` remains
independent. It can supply a checked pointer after either a same-page hit
or a successful probe on the neighboring page. CHEAP_MEMORY never enables
that boundary check by itself. RANGE_REUSE can already eliminate some
probes by reconstructing the host address from the table. Reusing the
pointer directly can save that lookup without reducing the probe count.

Run `cpu.continuous_fex_cheapmemory`. The teardown marker
`FEX_CHEAP_MEMORY N` counts translated accesses that consumed a proven
pointer, excluding the existing exact last-address shortcut. It is absent
when disabled. For isolated probe counts disable ADJACENT, RANGE_REUSE
and VALIDATED_RANGE and compare `FEX_RAM_INLINE` on the same executable.

### Optional frame-relative admission

Build a fresh prefix with `PS5_FEX_BUILD_CHEAP_ENTRY=1`. Set
`PS5_FEX_CHEAP_ENTRY=1` for primary continuous execution with prefix
polls, fast guards, FASTCUT, BUDGETREG, REGCUT, ENTRY_FAST and CHECKPAGE.
The default is off. The option occupies checked-plan bit 48.

For same-page singleton entries with SINGLE_ENTRY or eligible masked
prefixes with CUTMASK, the JIT reads the dispatch page filter from the
frame slot left free by register cuts. It still reads cancellation with
acquire ordering and checks both exact addresses on a page hit. Packed
and ordinary budgets retain their respective sign tests. Other entries
retain the existing lowering, including any configured paired path.

Run `cpu.cheap_entry` to compare accounting and checked-plan reuse.
`FEX_CHEAP_ENTRY N` reports translated sites, including zero when none
qualified. The marker is absent with this switch off.

### Experimental native deadline clock interval

Set `PS5_FEX_DEADLINE_500X=1` before creating a continuous primary FEX JIT
engine. Unset it or use `0` for the usual 1,024-charge clock interval.
This opt-in can detect an expired deadline **later**. The timeout value
does not change. The next native poll can be up to 512,000 guest charges
away, with no fixed wall-time bound on the delay.

The engine still checks the deadline on quantum entry. During native
execution the clock is due before an instruction when
`(remaining - 1) % 512000 == 0`. For a positive uninterrupted budget
the first such poll follows `(budget - 1) % 512000` charges, and the
final charge always has a poll if reached. Refills, helper instructions
and fallback preserve the remaining-budget phase. Unicorn retains
its own checks, including the charge on an expired native handoff.
AOT and other engines retain their normal behavior.

Only clock reads change. ExecuteThread slices stay at most 1,024 charges
to preserve the packed x24 representation. Cancellation, breakpoints,
service stops, fault and budget handling are unchanged. The teardown
line `FEX_DEADLINE_500X interval=512000 polls=N skipped=M` counts native
interval clock reads and omitted checks, including repeated visits to
the same boundary. It excludes entry and fallback checks. Short runs
need not reduce clock reads by a factor of 500. Use
`cpu.continuous_fex_deadline500` for boundary and fallback checks.

See [the native loop bridge](fex-invert.md) for opt-in execution and replay verification and [N0](fex-n0.md) for private checked-block profiling.

[Experimental static regions](fex-static-regions.md) describes the opt-in integer compiler, resident-state dispatch and live shadow checks.

See [experimental native ARM64 dispatch](arm-native.md) for profile-guided compilation and checked fallback accounting.
