# Scoped ARM64 integration

> **Archived integration procedure.** For a current generated guest, start
> with the [static worker test](../testing/README.md#check-a-generated-static-worker).
> Use [runtime validation](../testing/RUNTIME.md) to investigate an import stop.

Use an Apple silicon Release build with testing, checked FEXCore and Unicorn enabled. Follow the dependency setup in [the README](../../README.md#build-and-test). The tested build used Apple Clang 21 and the macOS 26.5 SDK. Use a fresh build directory. Set GAME to a private directory containing source/eboot.bin, source/sce_module and app0/sce_sys/param.json. The split view exposes only the two module paths from source. Asset lookups go to app0. Existing flat applications retain their layout.

```sh
cmake --build build -j 8 --target ps5_live ps5_inventory_probe content_split_test scoped_validation_fixture native_objects_test scoped_entry_test scoped_providers_test fallback_files_test scoped_apr_test
ctest --test-dir build -R '^(content.split|loader_plan|runtime.scoped_(archive|entry|validation_live|native|providers)|services.(native_objects|fallback_files|scoped_apr))$' --output-on-failure
```

The generated archive guest opens a file, requests four bytes at offset 37, and returns the loaded word and byte count as arguments to an intentional terminal call. Tests change the payload and check EOF under native ARM64. The optional sample run stages only the first 128 bytes of a supplied file in a temporary directory. That test still runs generated guest code.

```sh
build/content_split_test "$GAME"
python3 tests/runtime/scoped_archive.py build/ps5_live build/scoped_validation_fixture "$GAME/app0/appdata0.rpf"
build/ps5_inventory_probe --startup "$GAME"
PS5_VERIFY_ARCHIVE_SUFFIX=.rpf python3 tools/scoped_first_read.py build "$GAME"
```

The final command runs the actual executable twice under native ARM64. It requires native instruction retirement and matching first verified archive ranges. It exits with status 1 if no verified read occurs. The private game check is separate from CTest. Keep logs private.

For one diagnostic run use the command below.

```sh
PS5_VERIFY_ARCHIVE_READ=1 PS5_VERIFY_ARCHIVE_SUFFIX=.rpf build/ps5_live "$GAME" --execute-scoped --native-arm64 --validate-runtime
```

Set `PS5_VERIFY_ARCHIVE_READ=1` to compare guest memory with nonempty data copied by kernel read/pread, buffered stdio or APR. The helper script enables this check automatically. The optional `PS5_VERIFY_ARCHIVE_SUFFIX` filters guest paths by a literal, case-sensitive suffix. An empty or unset suffix accepts any file. The first successful match ends verification for that thread. It excludes EOF padding and loader reads. A readback failure is diagnostic and does not change the service result. Matching offsets and lengths alone cannot identify the file. No graphics or playability claim follows from the check.

## Private diagnostics

Set `PS5_IMPORT_REPORT=1` for `ps5_inventory_probe --startup` to emit import records on stderr. Each record gives the symbol index, module, library, identifier, type, binding state and two version words. The optional inventory regression uses `PS5_IMPORT_REPORT=providers` to append the selected guest address, or zero for a missing provider. Keep this output local. The normal JSON result stays on stdout.

Set `PS5_SERVICE_TIMING=1` for `ps5_live --execute-scoped` to log service attempts on stderr. A `SERVICE_NS` line contains the prior completed count, combined indexed and chain flip count at dispatch entry, module, identifier, handler thread CPU nanoseconds and completion flag. The timer includes service validation and excludes guest execution, waiting and printing the log line. Timing perturbs short calls. A failed or deferred call measures only the attempted dispatch. Keep diagnostics disabled for ordinary runs.

Run `python3 -B tools/service_trace.py "$PRIVATE/stderr.log"` on one run to get a JSON report. Flip count zero is startup. Each subsequent count becomes a complete interval only when the next count appears. The final count is an unfinished tail. The reducer rejects skipped or decreasing counts, missing startup and traces without a complete interval.

Only complete intervals with at least 5,000,000 ns count as violations. Sums include all attempts at their entry flip. The report sets `certification_allowed` to false even for zero violations. Do not certify the target or rank exclusive costs from these estimates.

### Service CPU calibration

Build `service_timer_fixture` on macOS and run `ctest --test-dir build -R '^services[.](trace|calibration)$' --output-on-failure`. The fixture drives the live timer with synthetic thread CPU clocks. The independent ledger subtracts successive per-thread snapshots at flips and sums those differences once. All values below are generated nanoseconds. Each row is a complete interval.

| Case | Ledger | SERVICE_NS | Explanation |
| --- | ---: | ---: | --- |
| Nested handlers | 12 | 19 | The inclusive outer span already includes the inner 7. |
| Retry | 24 | 24 | Both attempts count, even with the same prior completion count. |
| Crossing, first interval | 17 | 36 | The entry flip receives the entire span. |
| Crossing, next interval | 42 | 23 | The first interval took 19 from this one. |
| Deferred worker | 60 | 29 | The calling thread misses 31 on the worker. |
| Callback resume | 78 | 37 | Host continuation work after dispatch adds 41 outside the timer. |
| Graphics resume | 90 | 43 | The reducer ignores 47 in a separate `REWIND_NS` record. |

The indexed and chain paths increment the flip count before `surface_flip` returns. A total across both intervals hides that error. The callback case models untimed host work such as `ScopedBsearch::resume`, thread exit and bridge returns. The graphics case models `resume_graphics` outside dispatch. Guest callback execution, GPU elapsed time and waits are outside the ledger.

Nesting and worker handoff are synthetic coverage checks. They establish timer limitations without assuming a live nested dispatch or treating all asynchronous presentation as service CPU. The fixture does not measure either game's workload. Update each diagnostic discrepancy to zero when its accounting fix lands and verify coverage on private runs before enabling certification.

Set `PS5_TRACE_GPU_FAILURE=1` for `ps5_live --execute-scoped` to trace rejected PM4 packets during initial or resumed graphics chain staging. A `GPU_FAILURE` line identifies the sequence, segment, validation site and zero-based dword offset. The preview includes up to 24 preceding packets and eight starting at the failure. Only recognized control and register packets include operands, up to 24 words per packet including the header. The suffix lists up to 256 packet headers with offsets and declared lengths. `remaining` counts words left when decoding stops. Keep traces private because control operands can contain guest addresses. Successful submissions emit no diagnostic.

Set `PS5_SCOPED_COMPUTE_ISA` to an unused file path in a private local directory for `ps5_live --execute-scoped`. If graphics chain staging fails, the diagnostic looks for the first direct compute dispatch in the current segment. It verifies the program against the shader registry and checks memory ownership and readability before creating a file with mode `0600`. It never overwrites an existing path. The `SCOPED_COMPUTE_V1` text file records hexadecimal dispatch dimensions and flags, thread dimensions, program and resource registers, and up to 16 user register words. Missing user words appear as `--------`. The `bytes` line gives the available and captured byte counts. The `isa` line contains up to 64 KiB of shader code starting at the program entry, encoded as hexadecimal dwords. The diagnostic does not follow user descriptor pointers or change the reported submission failure. Leave the variable unset to disable capture. Keep the file private because it contains guest addresses and shader code.

Set `PS5_TRACE_APR_READS=1` for `ps5_live --execute-scoped` to emit one `APR_READ_ATTEMPT` line to stderr per executed APR file read. Commands rejected during decoding produce no attempts. Each line gives a session-local numeric file ID, byte offset, requested bytes, source bytes returned before EOF padding or failure, and status. Status 0 means the individual copy succeeded. Positive values are error numbers (2 for a missing file ID, 5 for I/O, 14 for a guest memory fault). Status −1 indicates an escaping exception. A later failure may roll back a journaled write, so the line cannot establish that the submission committed. The trace contains no paths, guest addresses or payloads. With service timing enabled, read lines precede the corresponding `SERVICE_NS` and their logging cost is included in the sample.

Set `PS5_TRACE_COMPARISONS=1` for `ps5_live --execute-scoped` to summarize completed `strcmp`, `strcasecmp`, `strncmp` and `strncasecmp` calls on stderr. Each `COMPARE_PROGRESS` line groups one operation, thread and session-local site ID. A batch closes at the next 128-flip boundary, after 32,768 comparisons, or when execution ends. Empty batches produce no lines. `first` and `last` are the flip counts at the first and last comparison in that batch.

- `lt`, `eq` and `gt` count negative, zero and positive results. For bounded calls, `limits` counts requested lengths of 0, 1–16, 17–256 and over 256. Unbounded calls leave all four counts zero.
- `pairs` counts distinct pointer pairs up to 64. `repeats` counts consecutive identical pairs. The left and right up/down counts compare each pointer with its predecessor within that group and batch.
- The tracker holds 64 groups. A new group can replace the least recently reported group that has no calls in the current batch. Each assignment gets a new increasing site ID, including when an evicted group returns. Retained groups keep their IDs. When all 64 groups are active, `COMPARE_OVERFLOW` counts calls from additional groups for that batch. Logging reads no guest memory and emits no strings, addresses or content hashes. Checkpoint restore starts a fresh diagnostic session.

Repeated pairs can also refer to buffers whose contents have changed. Compare the trend with APR offsets and flip activity before inferring a stalled search. Logging time is included in service timing.

Set `PS5_TRACE_SCOPED_SLICES=1` with `--execute-scoped` to sample guest PCs on CPU budget exits, including long stretches between services. A `SCOPED_SLICE` line on stderr gives the session-local budget exit sequence, guest thread index, guest PC and requested instruction quantum in decimal. The quantum is a scheduling limit. The backend does not report the actual retired count here. The trace emits the first 32 budget exits and then every seventh exit. Sequence numbers continue across flips and restart on a fresh session or checkpoint load. Service exits do not produce samples. Sampling reads no guest bytes and can miss short loops.
