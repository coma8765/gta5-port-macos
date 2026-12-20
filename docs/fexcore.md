# Experimental FEXCore execution on Apple Silicon

Unicorn remains the default. Both experimental modes are hybrids. A logged
`CPU_BACKEND` identifies the selected adapter. Its native component executes
a subset of x86-64. The rest of the program runs in the existing checked
engine. These experiments measure the cost of crossing that boundary.

## Build and selection

Use the normal Release CPU prerequisites and the same private collector as
for the control. Build the optional dependency outside the checkout.

```sh
experiments/fex/build.sh "$PREFIX"
cmake -S . -B "$BUILD" -DCMAKE_BUILD_TYPE=Release -DPS5_CPU=ON \
  -DPS5_FEXCORE=ON -DFEX_ROOT="$PREFIX" \
  -DPS5_PRIVATE_SMEM_COLLECTOR="$COLLECTOR"
cmake --build "$BUILD" --parallel 4
ctest --test-dir "$BUILD" --output-on-failure
```

Put exactly one selector immediately after `--execute-launch`. Without a
FEX-enabled build either request fails before guest startup.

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

## Execution and isolation

The loader installs owned host backing through uc_mem_map_ptr. A small
region lookup cache checks 4 KiB guest permissions independently of host
page size. Permissions remain authoritative in Unicorn. Partial tails, GPU
retirement, services, stacks and all guest data accesses stay on its checked
path. The Engine interface has no general unmap/remap operation. Executable
writes through the loader invalidate Unicorn translations. Each FEX entry
rechecks its complete source bytes. A change drops that entry and executes
the current instruction on the reference path.

FEX sees private immutable copies of whole register instructions. There is
no guest pointer dereference or guest branch into host memory. The compiler
accepts register forms of MOV, ADD, SUB, AND, OR, XOR, CMP, TEST, VXORPS and
VMOVD/Q. FEX works on a scratch frame with split NEON YMM storage. One batch
imports live inputs and one exports modified registers and arithmetic flags.
Logical operations resolve undefined AF like Unicorn. Other flags, TLS,
x87 and MXCSR remain in the owning guest context. Raw FEX probes on this
host produced correct ordinary scalar results but failed to update MXCSR on
division by zero and overflow. Scalar FP including FMA therefore stays on
the existing correction path.

Each straight-line fragment ends in a private trap that spills FEX registers
and returns to the dispatcher. It never delivers a guest service. A different
trap or unexpected end address fails the run. Real INT3, syscalls, faults,
branches, memory operands, single stepping and service returns stay with
Unicorn. Shorten execution by declining a fragment at a stop or deadline
poll boundary. Charge its original instruction count once. Cancellation is
observed at fragment boundaries. No changes are made to guest synchronization.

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

Direct links, loop transforms and cross-block allocation would require
checked memory lowering plus precise exits on each control-flow edge.
Blindly chaining host translations would bypass stop checks and could
dereference guest addresses as host pointers. Dead flag elimination is
safe only when a later writer covers the flags before any possible exit.
NEON arithmetic also requires an exact guest FP status implementation.

The AOT mode additionally walks each straight-line region backwards,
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
checked service RET shortcut. Native time includes state transfer, execution
and return. Residual time includes all other work in Engine::run, including
admission and Unicorn. A mixed run counts once toward fallback. The hit
fraction measures fragment reuse, not FEX internal lookup-cache hits.
First use includes compilation and execution. Thread time spans the full
submission interval including services. First frame time starts at the first
process monitor sample and includes launch qualification. Cold and warm
refer to the entry plan, not OS file caches.

## Local gameplay results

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

1. **Checked loads and stores in long basic blocks.** Add guest-address
   translation inside FEX IR before permitting general memory operands.
   Cache a checked guest page tag, mapping generation, permission bits
   and host addend. Reject cross-page, protected, GPU-pending and executable
   writes before any effect. A host pointer supplied by the guest must
   never reach a native memory operation.
2. **Register-resident arithmetic, compare and branch chains.** Form a
   control-flow graph from observed edges. Keep GPRs, vectors and pending
   flags in host registers across safe links. Commit only live outputs at
   exits, including precise faults. Charge original instruction counts at
   block boundaries and split blocks before a budget, checkpoint or poll.
3. **Scalar AVX and FMA inside those blocks.** Start with VADDSS, VMULSS,
   VFMADD213SS/SD and VDIVSS. Handle guest rounding, sticky exceptions,
   denormals, NaNs, signed zeros and VEX lane semantics before enabling
   any new lowering. Use differential traces for exceptional inputs.
4. **Loops with proven side exits.** Optimize only after memory and
   register handling can support multiple iterations without a round trip.
   Check cancellation and deadlines independently of branch direction.
5. **Native artifact restoration.** Treat this as a startup project. It
   cannot close the measured gameplay gap when all steady native entries
   already reuse compiled fragments.
