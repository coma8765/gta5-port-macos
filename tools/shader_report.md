# Compare live shader runs

## Collect matching logs

Run from the repository root in the [static Release environment](../README.md#build-and-test).
Set `SOURCE` to an authorized package or extracted folder, `TOOL_ROOT` to
the [trusted shader installation](../docs/user_interface/SHADERS.md#shared-shader-tools)
and `PRIVATE` to an existing private directory outside the checkout. Use
absolute paths. Keep the build and source unchanged across launches.

Ask the [static helper](arm_prebuild.py) for the signed worker that matches
the source. The generic `build/ps5_live` stays unbound. Run the preparation
and both windowed sessions in the same shell.

```sh
umask 077
unset PS5_EXPERIMENT_ARM_COLD PS5_FEX_CHECKED_PLAN PS5_SELECTED_EXECUTABLE_SHA256
WORKER=$(python3 -B tools/arm_prebuild.py --build-dir build --source "$SOURCE") &&
  RUN=$(mktemp -d "${PRIVATE:?Set PRIVATE}/shaders.XXXXXX") &&
  mkdir "$RUN/empty"
```

Continue only if preparation succeeded. Use the same input sequence
and close the window cleanly each time. The first launch starts with an
empty shader library and a new store.
The second reuses the store. The worker creates each request directory.
Keep both directories because the store references their exports. Check
each log for `ARM_STATIC_OWNER admitted=1` before comparing the sessions.

```sh
for phase in cold warm; do
  PS5_EXPERIMENT_ARM_STATIC=1 "$WORKER" --window "$SOURCE" --auto \
    --shader-library "$RUN/empty" --shader-requests "$RUN/$phase-requests" \
    --shader-exporter "$TOOL_ROOT" --shader-store "$RUN/store" \
    >"$RUN/$phase.log" 2>&1
done
```

For an optional control, set `LIBRARY` to the directory containing a
[prepared index](anyps5/README.md#preparing-a-realtime-shader-index).
With only `--shader-library`, the window uses the prepared library without
the store or a compiler for misses.

```sh
PS5_EXPERIMENT_ARM_STATIC=1 "$WORKER" --window "$SOURCE" --auto --shader-library "$LIBRARY" \
  >"$RUN/prepared.log" 2>&1
```

## Summarize the logs

Omit `--prepared` and its argument if you skipped the control. If a run
stopped before creating its request directory, omit that directory option
and keep the log.

```sh
python3 -B tools/shader_report.py \
  --cold "$RUN/cold.log" --cold-requests "$RUN/cold-requests" \
  --warm "$RUN/warm.log" --warm-requests "$RUN/warm-requests" \
  --prepared "$RUN/prepared.log" >"$RUN/summary.json"
```

Supply any subset of the three log arguments. Capture stdout and stderr
together in a new private file per launch. The optional request directories
provide worker timings from the corresponding full or projected
`shader-export.log`. Only supply a directory from the same run. Keep raw
logs, captures, paths and code private. The JSON report exposes aggregate
values, ordinals and allowlisted reasons. A zero CLI exit means the report
was readable. Inspect each run's `status` before comparing results.

## Reading the report

* `observed` means the renderer ended with at least one completed draw.
  `failed` records a fatal renderer error. `stopped_before_draw` means the
  session or renderer ended without a completed draw. `truncated` marks
  missing end evidence or unfinished work. A log can be both truncated and
  `before_first_draw`. Check `session_stop` separately for a host stop such
  as a deadline. Legacy logs without the new completion records cannot prove
  a live draw. The analyzer's `--live-index` describes historical inputs only.
* `cancelled_publication` identifies a final frame interrupted by session
  cancellation. Its lookups count as attempts. It contributes no completed draws
  or frame waits. This requires a single unfinished lookup sequence, a
  terminal `publish` cancellation, an executed graphics session reporting
  cancellation, matching queue statistics, no unrecovered failures and a
  renderer end marker. Earlier completed frames remain observable. Inspect
  each launch separately. Combining terminal session reports is invalid.
* `indexed_flips` counts retired indexed surfaces separately. `indexed_only`
  means the guest retired indexed surfaces without a completed draw on the
  `RT_SHADER_FRAME` path. This clears `before_first_draw` without inferring a
  shader sequence, compilation, or draw count from the flips. A missing
  counter stays null. Neither counter proves presentation.
  Before guest execution, `ambiguous_dependency` and `scoped_mapping_overlap`
  identify loader stops in `session_stop`.
* Compare `completed_draws` and `frames` over matching workloads. A warm
  restart with `lookups.restored` used the store. `lookups.prepared`
  identifies the configured index. `lookups.memory` is reuse of entries
  first compiled in this process. All three retain their origin on repeat
  binds. `missing` counts draws still needing a shader. Several misses may
  share one new job. Check `jobs.new` and `jobs.joined` separately.
* `presentation.first_presented` is true only for an explicit
  `WINDOW first_presented=1` from Metal. The final `WINDOW fps=...` record
  supplies `submitted` (window `frames`), `shown`, `completed`, `dropped` and
  `failed`. A late callback can log the marker before or after the window
  prints a snapshot with `shown=0`. The report keeps both values in either
  order. A duplicate marker or a marker paired with `completed=0` is invalid.
  Missing evidence stays `null`, including the entire `presentation` object
  for headless logs.
  Newer logs split `dropped` into `dropped_occluded`
  (hidden preview), `dropped_closed`, `dropped_backpressure` (all presentation
  slots busy) and `dropped_no_drawable`. These reports follow the command
  drain and require `completed + failed + dropped == submitted`. The
  `shown` count tracks display callbacks separately. Older logs without
  the four causes may have fewer recorded outcomes than submissions.
  Verify menu visibility and manual input separately.
* `first_failure` gives the sequence, stage, reason and zero-based draw
  when known. Sequence zero denotes setup. A batch error names the first
  dependent draw unless the importer identifies a particular packet.
  `fallbacks` counts projection retries. `recovered` requires a successful
  full import and at least one completed draw in that sequence.
* `timings_us` gives sample count, median, nearest-rank p95 and maximum in
  microseconds for each interval. Missing measurements are `null`. Zero
  microseconds can represent a measured sub-microsecond interval.
  `blocked_pct`, `wait_free_frames` and `wait_free_pct` use only completed
  frames. A wait in a failed frame still contributes to `draw_wait`.

## Log fields and timing boundaries

New `RT_SHADER_*` records start with the submission sequence followed by
decimal fields, except for the end marker. Attempts include failures.

| Record | Fields and interpretation |
|---|---|
| `RT_SHADER_LOOKUP` | `prepared memory restored missing` count draw lookups, including seed ranges and preloaded or aliased store entries. `lookup_us` covers preparation lookup excluding foreground store calls, or synchronous cache binds on the direct path. `restore_us` covers foreground attempts, including misses, only when a store was consulted. |
| `RT_SHADER_RESTORE` | `draw reason` identify a rejected store entry. A compatible compiler can still resolve the miss. |
| `RT_SHADER_QUEUE` | `new joined` count unique keys and shared futures in a started batch. `us` is enqueue to worker start. Final `RT_SHADER_STATS` supplies definitive job counts, including jobs cancelled before starting. Direct replay has no queue. |
| `RT_SHADER_EXPORT` | `projected=1` selects a reduced submission and `0` a full one. `us` is inclusive handoff wall time through the response. `ok=0` counts an export failure. |
| `RT_SHADER_IMPORT` | `projected us ok` describe import and validation of a returned pack. An invalid returned pack stops replay. Only a declined projection can trigger a full retry after an export request. |
| `RT_SHADER_PIPELINE` | `draw us ok` cover one Metal pipeline creation, including archive lookup and retry. A resident pipeline emits no creation sample. A draw can require a second pipeline. |
| `RT_SHADER_FAILURE` | `stage reason` and optional `draw` describe the first unrecovered failure. Worker exceptions propagated through futures count once. |
| `RT_SHADER_FRAME` | `draws` counts resolved packets after successful GPU replay. `wait_us` measures blocking on the draw thread, including a synchronous request. `blocked` records whether it waited before rounding. `RT_SHADER_WAIT` times each blocking event. |
| `RT_SHADER_END` | Renderer shutdown. No sequence or fields. |

`RT_SHADER_WARMUP.import_us` measures background pack loading. Older
logs can include a startup join in `RT_SHADER_STARTUP.join_us`. `RT_SHADER_PREP.us`
is the successful worker batch duration. `RT_EXPORT_WORKER` reports the
request and, where measured, process spawn or setup wait. A separate
`RT_EXPORT_STARTUP` can report spawn and complete setup once. Worker
`RT_EXPORT_HANDOFF.elapsed_us` measures the worker side. In each request's
private log, `RT_SHADER_TIMING.guest_export_us` covers guest export and its
manifest checks. `RT_SHADER_TIMING.compile_us` covers the verified Metal pack
build, including cache reuse and validation. Both record failed attempts.
Unreached phases and older logs without these samples stay null. These intervals
can overlap. Never sum them or use them as frame stalls.
See the [performance suite](anyps5/shader-perf.md)
for matched cold, worker-ready, disk and resident measurements and bytewise
GPU comparisons. The live report alone cannot prove pixel equivalence or
gameplay.

For indexed compiler jobs, `indexed_translations` reports jobs and persistent
stage hits and misses from `INDEXED_TRANSLATIONS`. A hit reuses MSL and ABI
bytes after SPIR-V validation. This excludes in-job reuse. These counters
can advance before Metal execution or a flip. Check `indexed_flips` and
`presentation` separately. Older logs without counters report null.

## Generated tests

```sh
python3 -B tools/test_shader_report.py
python3 -B tools/anyps5/test_shader_perf.py
ctest --test-dir build --output-on-failure \
  -R '^(gpu\.(shader_report|shader_export_worker|shader_perf\.contract|shader\.projection|realtime\.shader_cache|arm_host_time)|live\.(window\.(automatic_errors|automatic_compiler|export|shader_store)|shader\.queue)|integration\.animal_well\.runner)$'
```
