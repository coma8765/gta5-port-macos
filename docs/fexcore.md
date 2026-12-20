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
