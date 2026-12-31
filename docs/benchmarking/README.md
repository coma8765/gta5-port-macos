# Benchmarking

Use the same **Automatic** launch path and stop condition for every game.
Record the workload, baseline, target and unit before changing code. Measure
worker preparation, execution and frame presentation separately.

## Choose what to measure

| Question | Measurement | Procedure |
| --- | --- | --- |
| How long does static preparation take? | Cold build time and verified warm reuse | [Cold build audit](../architecture/COLD_BUILD_AUDIT.md) |
| Did Automatic use the prepared worker? | Cache reuse, admission and native instruction counts | [Generated startup run](#generated-startup-run) |
| How long until the first graphics packet? | Process, session and engine elapsed time | [Time the prepared worker](#time-the-prepared-worker) |
| Did the CPU execute the expected code? | Native coverage and checked fallback work | [CPU measurements](CPU.md) |
| Can I compare prepared applications or offscreen runs? | Startup spread, menu images and frame completion intervals | [Session measurements](SESSIONS.md) |
| How smoothly does the generated scene display frames? | Confirmed presentations, dropped frames and frame time percentiles | [Desktop checks](../../README.md#generated-interactive-desktop-checks) |

## Generated startup run

Use the [static Release build](../../README.md#build-and-test) and its Python
environment. First run the [generated worker checks](../testing/README.md#check-a-generated-static-worker).
From the repository root, generate one graphics fixture and launch it twice.
Static compilation discovers code from the selected image without a training
trace. The fixture generator creates the `graphics` directory itself.

```sh
scratch=$(mktemp -d) &&
  build/scoped_validation_fixture "$scratch/graphics" 1 graphics &&
  (
    set -e
    for run in 1 2; do
      PS5_ARM_LAUNCH_TIMING=1 python3 -B tools/arm_prebuild.py \
        --build-dir build --source "$scratch/graphics" --launch --auto \
        --stop-after-first-submission --validate-runtime
    done
  )
```

Read the [launch records](../architecture/STATIC_COMPILATION_ARCHITECTURE.md)
for each run in order.

1. `ARM_PREBUILD` reports preparation. Record `cache_hit` and `total_ms`.
   The second run should hit the cache with `compile_ms=0`. The first may
   also hit because the cache uses content and build identity. A new fixture
   path does not guarantee a cold build.
2. `ARM_STATIC_OWNER admitted=1` confirms that the loaded image matched
   the prepared worker. `ARM_COLD_OWNER` identifies a first-touch session.
   Exclude first-touch results from a static comparison.
3. In the live session, check for a positive fourth numeric field in
   [`ARM_NATIVE`](../../src/cpu/fexcore.cpp). It counts work performed by
   generated code. A missing sample leaves native execution unverified.
4. Expect `reason=submission_ready`, `frames=0` and `retired_submissions=0`.
   This stop occurs before GPU dispatch. No image has been presented.

## Time the prepared worker

Use the same shell and fixture. Ask the helper for its signed worker path.
Use this path for timing. The generic `build/ps5_live` stays unbound.
The helper links a separate worker for the selected image.

```sh
worker=$(python3 -B tools/arm_prebuild.py --build-dir build --source "$scratch/graphics") &&
  python3 -B tools/first_submission.py "$worker" "$scratch/graphics" --native-arm64
```

This [diagnostic](../../tools/first_submission.py) runs a scoped session.
Its `--native-arm64` option checks for executed precompiled instructions
and reports `precompiled` and `precompiled_pct`. Preparation finishes before
the clock starts. These three elapsed intervals overlap.

| JSON field | Interval in milliseconds |
| --- | --- |
| `wall_ms` | Starting the worker through process exit |
| `session_ms` | Time inside the scoped session loop |
| `engine_ms` | Sum of guest engine runs inside that loop |

For a separate first-touch diagnostic, use that build's executable with
`--verify-jit-refusal` in place of `--native-arm64`. On a host without JIT
write protection, `status=unavailable` confirms refusal and supplies no
timing sample. Report the reason and exclude it from statistics.

## Compare revisions

1. Record both commits, hardware, toolchain, build options and cache state.
   Use the same fixture and stop condition for each revision.
2. Run on an idle machine without concurrent builds or tests. Alternate
   baseline and candidate runs. Keep cold and warm samples separate.
3. Compare [compiler behavior](../architecture/STATIC_REFERENCE.md) before
   comparing times. Report the metric, unit, sample count, median and range
   for each revision, any exclusions and whether the candidate met the target.
   Keep private inputs, generated workers and raw logs out of public reports.

## Serialized CPU reports

The [serialized CPU comparison](../../experiments/cpu/README.md#serialized-unicorn-diagnostics)
uses a fixed synthetic workload. Its [report schema](result.schema.json)
requires a schema version, track, status, reason and last completed stage.
Treat `blocked` as a missing prerequisite. A `fail` needs the recorded
reason and stage for diagnosis. Use `python3 -B tests/cpu/test_serialized.py`
to check report handling without running the timed workload.
