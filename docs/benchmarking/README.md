# Benchmarking

## Choose what to measure

| Question | Measurement | Procedure |
| --- | --- | --- |
| How long does it take to prepare a signed static worker? | Cold build time | [Cold build audit](../architecture/COLD_BUILD_AUDIT.md) |
| How long until the first graphics packet? | Elapsed startup time | [Generated startup run](#generated-startup-run) |
| How smoothly does the generated scene display frames? | Confirmed presentations, dropped frames and frame time percentiles | [Desktop checks](../../README.md#generated-interactive-desktop-checks) |

## Generated startup run

Use the [Apple silicon Release build](../../README.md#build-and-test)
with CPU support and testing enabled. Run from the repository root.
The fixture generator needs a fresh output path for each run.

```sh
cmake --build build --target scoped_validation_fixture ps5_live
scratch=$(mktemp -d) &&
  build/scoped_validation_fixture "$scratch/graphics" 1 graphics &&
  python3 -B tools/first_submission.py build/ps5_live "$scratch/graphics" --verify-jit-refusal
```

The [timing script](../../tools/first_submission.py) stops before GPU
dispatch. A successful sample has `frames=0` and `retired_submissions=0`.
The three elapsed intervals overlap. Read them separately.

| JSON field | Interval in milliseconds |
| --- | --- |
| `wall_ms` | Starting the worker through process exit |
| `session_ms` | Time inside the scoped session loop |
| `engine_ms` | Sum of guest engine runs inside that loop |

If the host lacks JIT write protection, the script can verify that the
worker refused to start. A result of `status=unavailable` supplies no timing
sample. Exclude it from statistics and report the reason.

## Compare revisions

1. Record both commits, hardware, toolchain, build options and cache state.
   Use the same fixture and stop condition for each revision.
2. Run on an idle machine. Alternate baseline and candidate runs, and keep
   cold and warm samples separate.
3. Check the result and workload before comparing times. Report the metric,
   unit, sample count, median and range for each revision. List exclusions.
   Use the [reference checks](../architecture/STATIC_REFERENCE.md) when
   comparing static compiler behavior.
