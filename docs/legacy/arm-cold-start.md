# ARM64 cold-start evidence

> **Historical cold-start probe.** This study measured on-demand compilation.
> For current signed-worker preparation and reuse, use the
> [cold build audit](../architecture/COLD_BUILD_AUDIT.md).

[C0, #1120](https://github.com/coma8765/gta5-port-macos/issues/1120) separates a fresh process, an empty title-code cache and a build with no prelinked game. A CPU qualification cache hit says nothing about the title-code cache. The normal launch and the six-session menu matrix keep their existing behavior.

## Reproduce the probe

Use the checked Release dependencies from [the FEX guide](fexcore.md), a new private build directory and an authorized source. The C0 probe uses the shared `PS5_EXPERIMENT_ARM_COLD=1` rollout switch only for its child process.

```sh
umask 077
cmake -S . -B "$BUILD" -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DPS5_FEXCORE=ON -DPS5_CPU_AUTO_PGO=OFF -DPS5_SOURCE_SMEM_COLLECTOR=ON \
  -DUNICORN_ROOT="$UNICORN_ROOT" -DFEX_ROOT="$FEX_ROOT" \
  -DPS5_STB_VORBIS_FILE="$STB_VORBIS" -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
python3 -B tools/bench_peer.py --wait 900 -- cmake --build "$BUILD" --parallel 4 --target cold_guest_test ps5_live
ctest --test-dir "$BUILD" -R '^(cpu.cold_guest|runtime.arm_startup|runtime.arm_preflight)$' --output-on-failure
python3 -IB tools/session_matrix.py --arm-case cold --build "$BUILD" --source "$AW" --output "$PRIVATE/cold"
python3 -IB tools/arm_runtime_criteria.py "$PRIVATE/cold/stderr.log" --arm-case cold --build "$BUILD"
```

Each of the last two commands currently exits 1 with `cold_compiler_unavailable`. For the warm capability probe use an existing private cache directory. A single non-game sentinel file suffices to test the missing loader.

```sh
mkdir -m 700 "$PRIVATE/sentinel"
printf 'probe\n' > "$PRIVATE/sentinel/input"
python3 -IB tools/session_matrix.py --arm-case warm --build "$BUILD" --source "$AW" \
  --cache-root "$PRIVATE/sentinel" --output "$PRIVATE/warm"
python3 -IB tools/arm_runtime_criteria.py "$PRIVATE/warm/stderr.log" --arm-case warm \
  --build "$BUILD" --cache-root "$PRIVATE/sentinel"
```

The driver removes inherited `PS5_*`, `LLVM_*` and `DYLD_*` variables, makes a new private training root and starts a fresh `ps5_live IMAGE --arm-cold-preflight` process. It supplies `PS5_ARM_COLD_CASE`, `PS5_ARM_INPUT_ROOT` and `PS5_ARM_CACHE_ROOT`. Cold requires an empty directory, including hidden entries. Warm inventories existing files. The dedicated command checks source metadata and linked-program presence, then exits before image loading, qualification or guest execution. No backend fallback is possible in this command.

The verifier checks the executable and CMake cache digests, static and generated header settings, fixtures, manual profile inputs and compiler profile flags. A synthetic local PGO artifact is inventoried separately. The child independently reports whether a program is linked. Changed roots, a changed build or log, an unexpected read, missing evidence or a nonzero pending count return 2. Keep all files in the result directory private. Only publish aggregate JSON. This inventory covers the build inputs and explicit preflight path. It cannot audit arbitrary filesystem access in a future compiler. Such a compiler must record its actual reads before it can qualify.

## Pinned results

On base `43e852e2` with the C0 probe and guest fixture in `71ad3f60`, the authorized Animal Well input from [#1099](https://github.com/coma8765/gta5-port-macos/pull/1099) reached both probes. The no-header cold probe stopped at `cold_compiler_unavailable`. The warm sentinel probe stopped at `warm_loader_unavailable`. Both recorded zero training and cache reads. Neither reached an image-ready event or a first frame. The process duration includes spawn and teardown. It cannot establish startup cost. The next work is [first-touch generation](https://github.com/coma8765/gta5-port-macos/issues/1125) and [warm loading](https://github.com/coma8765/gta5-port-macos/issues/1124).

The profile-free `cpu.cold_guest` fixture passed on Unicorn and checked FEX. It tests a direct loop, indirect jump, LAHF flags, two service boundaries and resumption. Generated execution of this fixture remains a future compiler check.

## Recheck the optimized control

Use independent private #1099 replay directories with their original `inputs.json`, `options.json`, `build.json`, logs, exit status, samples and observations. The pinned replay below compares the first candidate against the first reference. Keep the original executable, linked header and CPU profile available. The verifier compares executable and header digests with the recording, requires identical controls and inputs, then checks terminal guest state, frame identities, captures and the complete lag-one GPU drain.

```sh
python3 -IB tools/session_matrix.py --arm-case optimized --build "$OPTIMIZED_BUILD" \
  --reference "$ABBA/before1" --replay "$ABBA/after1" --first 1822 --last 1940
```

Exit 0 verifies the control evidence. Performance misses remain explicit. All 1,940 frame identities and 15 capture files matched. The #1099 comparison window excludes the first gameplay transition at 1821. Its 119 frames include the final drain. The outer-clock diagnostic gives the following milliseconds.

| Interval | Mean | Median | p95 | Maximum | Over target |
|---|---:|---:|---:|---:|---:|
| Inclusive CPU upper bound | 14.830 | 14.708 | 15.962 | 18.878 | 119 of 119 over 10 |
| Adjusted host | 23.651 | 23.427 | 25.792 | 29.967 | 119 of 119 over 16 |

The selected replay's 6.398 ms of linked preparation excludes offline training, graph generation and Clang. It provides no cold-start result. The FEX call fraction was 0.3743% for gameplay, 0.6915% for the full run and 19.7165% for the first return, also the worst return. Only that return missed the 1% threshold. The 4,165 gameplay calls retired zero guest instructions. Diagnostic counters and clocked controls cannot certify release performance.

## Timing and denominators

A future successful `ARM_STARTUP` JSON receipt uses one monotonic nanosecond domain for `selection_ns`, `image_ready_ns`, `first_guest_ns`, `first_flip_ns` and `drain_ns`. The first flip must match the first Metal retirement. Final drain requires no pending work. Keep the external process clock separate. The synthetic tests exercise these fields while production cold and warm emit only unsupported receipts.

Record `intervals` as arrays of stage, start, end and blocking boolean. Include lookup, queue, codegen and publish by the first flip. Include synchronous helpers and lock waits. Use an explicit zero-duration observation for an unused stage. Cold requires actual code generation and publication before the first guest instruction. The verifier merges overlapping blocking spans and clips them to selection through first flip. The union must equal `blocking_ns` and remain below 70 ms. It measures later blocking work in disjoint retirement windows with a 16 ms ceiling. Background work alone receives no blocking charge. GPU credit uses only the verified overlap from `arm_host_time.py`.

* Dispatch share divides checked FEX calls, including retries and empty calls, by those calls plus productive ARM entries. Internal branches stay outside this denominator. Generated and FEX instruction counts use total guest charges.
* Validation frequency divides all ordinary native validation attempts by successful ordinary accesses, summed across the four disjoint `ARM_ACCESS` classes over the same frames. Include failed checks. Exclude nested subset rows.
* Mapping CPU share divides non-overlapping emulator mapping, translation and grant-maintenance thread CPU time by total runtime thread CPU time across the same owner, workers and frames. Sum intervals per thread. Exclude guest payload copies, sleep and device execution. The target is strictly below 2%. Wall intervals and translation counts cannot supply this denominator. Unmeasured fields stay null.
