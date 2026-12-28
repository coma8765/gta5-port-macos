# Native CPU experiment and frame budgets

Use the [native ARM64 build guide](arm-native.md) to prepare a trusted generated program and the checked backend. The experiment is off by default. Start the existing live command with `PS5_EXPERIMENT_ARM_RUNTIME=1`. Keep the content, generated code, training files, logs and captures private.

## What changes

The live launcher expands the preset after qualification. It requires a compatible checked primary launch and a generated program. It works with automatic selection and explicit `--experimental-fexcore`. It leaves Unicorn, AOT and checkpoints alone. Explicit feature settings take precedence. `PS5_EXPERIMENT_ARM_NATIVE=0` disables native execution. `PS5_FEX_PRIMARY_DEFAULTS=0` suppresses preset expansion. If the caller already selected native execution, the runtime flag itself still controls wait handling and preparation.

| Preset default | Scope |
|---|---|
| Primary, continuous, ARM native | Use the existing ARM dispatcher before checked FEX |
| `PS5_EXPERIMENT_ARM_CLOCKLESS=all` | Eligible live launch after bounded preparation. Preserve cancellation, explicit limits, faults and guest timers |
| `PS5_EXPERIMENT_ARM_WORKER_FENCES=1` | Park a child while the owner publishes required GPU writes, then resume on the child host |
| `PS5_EXPERIMENT_ARM_HOST_SPANS=pages` | Reuse verified permission intervals for ordinary and GPU-visible data |
| `PS5_FEX_LAZY_STATE=1`, `PS5_EXPERIMENT_ARM_SERVICE_RESUME=1` | Reuse controls for one eligible checked service return when built with `-DPS5_ARM_SERVICE_RESUME=ON`. Set the latter runtime option to `verify` for a separate readback run |
| `PS5_EXPERIMENT_ARM_SHARE_INPUTS=1`, `PS5_EXPERIMENT_ARM_SMEM_SCRATCH=1` | Reuse immutable draw inputs and per-pass scratch storage on supported capture paths |

The flag does not enable timing, change frame lag or install a generated program. The direct CPU API does not run the launcher's preset expansion. In a native metrics build the flag times the first live text check even with an empty hint inventory. Cancellation and timeout are checked again after preparation. A warm record alone cannot establish a matching executable. Require accepted, productive native entries as well.

Under this preset, both eligible full launches and `--execute-session` require a matching immutable program, successful preparation inside the original limit and live cancellation before dropping the implicit limit. Detailed timing reports the paused preparation checks separately as `ARM_PREPARE_DUE`. Check the match bit as well as the frame counters. A successful scoped admission reports `ARM_SESSION_CLOCKLESS 1`. An explicit `--scoped-seconds` value, validation, checkpoints and legacy `--execute-scoped` keep finite limits. Guest requests for timed waits still use the guest clock.

## Control flow

```mermaid
flowchart LR
    S[Session] --> W[Guest host thread]
    W --> A{ARM entry available?}
    A -->|yes| G[Native graph]
    G -->|local branch or linked call| G
    G -->|indirect target or return| L[Native lookup]
    L -->|hit| G
    L -->|miss| A
    A -->|no or declined| F[Checked FEX]
    F -->|progress| A
    F -->|unsupported or blocked| R[Checked reference or fault]
    G -->|service or yield| S
    R --> S
```

Direct edges already run in generated code. Dynamic returns retain the real guest stack read. The checked adapter still owns the transition into and out of the graph. A zero-retirement FEX call may have checked permissions or serviced a refill. Its presence in a trace cannot justify skipping the call.

```mermaid
sequenceDiagram
    participant S as Session owner
    participant H as Child host
    participant M as Metal
    S->>H: Dispatch guest
    H-->>S: Import that must wait
    Note over H: Keep worker and guest context
    S->>M: Submit work
    S->>H: Wake and recheck saved import
    H-->>S: Overlapping GPU access
    S->>M: Join required producer
    M-->>S: Completion
    S->>H: Publish writes and resume
    H-->>S: Actual exit
    Note over S,H: Retire host before reusing slot
```

A timer, park, sleep or queue wait removes the guest from the runnable set and retains its worker. Retirement still releases the worker. The owner and children transfer exclusive access to one engine. This provides affinity and preserves the scheduler. Running guests concurrently would also require private register banks, thread-safe translation state, guest memory ordering and a publication mechanism for services, permission changes and code invalidation.

## Separate compiler experiment

Generate a private header with `--graph-data-offsets` alongside `--graph-trace` and `--graph-offsets`. This changes the generated program, so compare two separately generated and trained executables. The option is independent of the live preset. Omitting it preserves the original generator.

A graph retains one writable host range from a successful checked access. Every candidate computes the address again from current registers and checks the entire width before using the pointer. A miss uses the existing memory window. Read-only backing never supplies a writable range. A graph exit drops the pointer. Map changes, GPU fences and service callbacks require a paused engine. Guest stores and loads still execute in order. This relies on single-owner execution.

```mermaid
flowchart TD
    A[Current address and width] --> B{Within borrowed writable span?}
    B -->|yes| H[Host load or store]
    B -->|no| C[Ordinary checked window]
    C -->|writable grant| D[Remember span for this graph]
    D --> H
    C -->|read only| E[Read without extending grant]
    C -->|denied| F[Publish exact prefix and exit]
    H --> G[Drop grant at graph exit]
    E --> G
```

For synthetic validation build the fixture with `-DPS5_ARM_NATIVE_FIXTURE=ON` and no private header. Run `cpu.native_graph`, `cpu.native_graph_plan`, `runtime.native_waits`, `cpu.native_threads` and `runtime.live_limits`. Run `native_graph_test --benchmark-data` separately. It times a dependency chain on uniform and mixed permissions, checks the full output state and alternates execution order. The reported time per load includes loop work.

## Measure the same workload twice

1. Use detailed timing for correctness. Check all frame identities, output digests, the stable terminal result, thread counters, native charges and every FEX entry delta. Run `tools/arm_runtime_criteria.py` on the complete log with the chosen inclusive window. A counters-only run cannot prove absence of deadline reads.
2. Use the [outer clock](arm-native.md) build and host timing in fresh processes. Run both orders with counters only. Use frame lag one and retain the final drain. Include the first measured return even when it publishes a frame submitted before the interval. Use the same reference and settings in each comparison.

```sh
python3 -B tools/arm_runtime_criteria.py "$DETAIL" --first "$FIRST" --last "$LAST"
python3 -B tools/arm_outer_clock.py "$TIMING" --first "$FIRST" --last "$LAST" --upper-only --rows
```

The first command reports `fex_zero_retirement_min`. Each frame contributes at least the positive difference between checked FEX calls and FEX retirements. An instruction retired on a different frame cannot make a call productive. Use `generated_charges`, `fex_retired` and `total_charges` to distinguish work from call frequency. Service and reference charges may be present in the total.

The second command assumes `PS5_EXPERIMENT_ARM_OUTER_UPPER=1`. For a separate split diagnostic omit that setting and `--upper-only`. The `gameplay_budget` object counts CPU upper at or below 10 ms and adjusted host at or below 16 ms on the **same** return. A pass requires every measured return to satisfy both inequalities. The historical 16 and 20 ms counts remain available. The tool reports diagnostic data and exits successfully on valid evidence even when the target fails.

Use elapsed return time less only calibrated device execution inside a blocked wait. Include capture, publication, CPU encoding, residual wait and services. CPU upper keeps every unclassified interval. Neither measure proves a mapping cost below 2%. At the CPU limit the mapping allowance is strictly below 200 microseconds per frame. Validate it separately using matched address traces and active-thread samples, including cache hits and misses.

## Where the remaining time can go

Count the same work on the two sides of each experiment. A return through the engine clock excludes part of scheduling. Use that clock to locate costs and use the inclusive outer CPU bound for acceptance. A frame that performs fewer services or retires less guest work is a different workload.

### Find paths worth compiling

Use the existing private block inventory, the graph training trace and separate later traces. This command performs an offline study and emits aggregate JSON only.

```sh
python3 -B tools/native_path_study.py --profile "$PROFILE" --warm-sites "$SITES" \
  --graph-trace "$TRAIN" --replay "$HELD_OUT_1" "$HELD_OUT_2" --width 32 --top-k 64
```

The planner splits each graph invocation into nonoverlapping sequences of at most 32 basic blocks. It ranks those sequences by training visits times decoded steps and shares identical prefixes. At replay, only an observed next label can advance the prefix. A miss prevents re-entry until the next real graph invocation. `matched_steps` includes work before a side exit. `exact_steps` counts only complete matches. Both assume the entered blocks complete. Trace entries do not establish retirement, permissions or time. A path that occurs often may already be inexpensive.

For the first implementation, select a small set from the profile and compare with the current graph emitter under identical entry and exit conditions. Use changes in emitted code size, new spills, side exits and elapsed time to decide whether to expand it.

```mermaid
flowchart LR
    B[Graph entry] --> G{Program, budget and ranges valid?}
    G -->|no| O[Ordinary generated graph]
    G -->|yes| T[Selected call and continuation]
    T --> P{Actual target and access match?}
    P -->|yes| T
    P -->|no| E[Publish precise registers, flags, PC and budget]
    E --> O
    T --> S[Service boundary]
    S --> R[Drop all borrowed memory ranges]
    R --> H[Validate and run handler once]
    H --> J{Checked return still valid?}
    J -->|yes| B
    J -->|no| W[Resume at the completed service return]
```

The second diagram is a proposal. The current compiler already carries local registers and some stack proofs. The change would specialize joins by predecessor, keep guest lanes and deferred flags in native values, and materialize only live state on the exit taken. Retain exact cancellation and exception semantics, the real stack word and the actual guest stores. A checked helper for a rare instruction should resume in the selected path when its contract permits. Alias uncertainty must take a path that preserves every access in order.

### Decide by budget, then by experiment

* Measure active CPU shares first. If a fraction p of total CPU runs s times faster, the best reduction from that work alone is p × (1 − 1/s) before new costs. A 17 ms budget needs a reduction of 41.2% to reach 10 ms. A local 2× change therefore needs 82.4% coverage of **time**. Trace step counts measure a different quantity.
* Test the first continuation with pure scalar services. Keep logical dispatch, import results, floating-point effects and a unique post-effect resume point. Compare both successful and failed returns, writes, cancellation and nested callbacks against the checked service path. Extend to mutable handlers only after ordered effects match. At 10,000 calls per frame 100 ns net per call buys 1 ms.
* Publish validated packet descriptions for CPU planning as they become complete. Retain versioned input lifetimes through GPU retirement. Recheck binding versions, hazards and backing at submission. Dirty inputs must use ordinary capture. Preserve labels, join order and the final drain. Credit only overlap visible on the same return.
* Keep a single execution owner until worker overlap actually appears in the target window. Independent engines need private guest state, translation invalidation, atomics, memory ordering and service synchronization. A worker microbenchmark cannot demonstrate a gameplay gain on a route without handoffs.
* Measure cold installation separately. A prepared native program moves generation and training offline. A future background compiler should build immutable fragments away from the frame thread, validate the current text and publish at a safe point. Keep the existing path available until a complete fragment is ready. Count all publication stalls and compiler contention when checking the 16 ms limit.

## Engineering references

* [QEMU translator internals](https://www.qemu.org/docs/master/devel/tcg.html) describes direct chaining and reconstruction of guest state on exits.
* [QEMU multi-threaded translation](https://www.qemu.org/docs/master/devel/multi-thread-tcg.html) and [FEX memory model emulation](https://github.com/FEX-Emu/FEX/blob/main/FEXCore/docs/MemoryModelEmulation.md) explain the synchronization and ordering work needed before parallel execution.
* [Apple's architecture guide](https://developer.apple.com/documentation/apple-silicon/addressing-architectural-differences-in-your-macos-code) explains why page size must be queried. A host allocation can contain several differently protected guest pages.
* [Metal buffering guidance](https://developer.apple.com/library/archive/documentation/3DDrawing/Conceptual/MTLBestPracticesGuide/TripleBuffering.html) explains the lifetime requirement for CPU updates overlapping GPU reads.
* [DynamoRIO traces and state restoration](https://dynamorio.org/API_BT.html) discusses hot block sequences and state at exits.
* [LLVM runtime pointer checks](https://llvm.org/docs/Vectorizers.html#runtime-checks-of-pointers) gives an example of selecting a fast path only when ranges permit it.
