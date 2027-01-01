# Measuring CPU work

For whole sessions start with the [generated startup benchmark](README.md#generated-startup-run).
Keep signed worker preparation, guest execution and presentation separate.
Use [generated CPU checks](../testing/CPU.md) before timing a compiler change.

## Interpret a scoped run

The [first-submission diagnostic](../../tools/first_submission.py) requests
a native session with timing enabled. For a separate scoped diagnostic,
`PS5_EXPERIMENT_SCOPED_CPU_TIMING=1` enables cumulative
[`SCOPED_CPU` records](../../experiments/live/scoped_cpu_timing.hpp).
Use a summary or subtract two records from the same session.

- `engine_ns` covers completed engine runs, including fallback.
- `dispatch_ns` includes that engine time plus scheduling, retries and waits.
- `residual_ns` is `elapsed_ns - dispatch_ns`. These are wall intervals.
  Adding `engine_ns` to `dispatch_ns` would double count guest execution.

For a linked program check [admission and native charges](../architecture/STATIC_COMPILATION_ARCHITECTURE.md#trace-a-generated-guest-twice).
A request for checked execution can refill without retiring an instruction.
Count fallback requests separately from work completed. A missing counter
leaves that measurement unknown. Keep memory statistics and detailed traces
out of scored timings.

## Interpret memory diagnostics

For an isolated graph fixture use `PS5_ARM_MEMORY_STATS=ON` with
`PS5_ARM_FIXED_PAGES=OFF`. Keep it in a separate build. The
[diagnostic counters](../../src/cpu/arm_native.cpp#L740-L790) measure
generated memory operands. Instruction fetch, service internals and
checked fallback lie outside this count.

Count a successful range check once even when several operands use it.
`ARM_PROVEN` overlaps the affine access count. Existing direct hits in
`ARM_MEMORY` belong in the baseline. To test a wider grant, compare
correctness first and time uninstrumented binaries in both orders.
Earlier [stack](https://github.com/coma8765/gta5-port-macos/issues/1091)
and [loop](https://github.com/coma8765/gta5-port-macos/issues/1092)
experiments each changed the sign of the timing difference when the
order reversed. Neither established a repeatable speedup.

## Measure instruction coverage offline

Use [`static_coverage.py`](../../tools/static_coverage.py) to locate where
frequently observed instructions disappear during compilation. Freeze the
image, executable range and inclusive frame window before comparing builds.
Keep evaluation samples out of training. Keep all raw inputs private.

```sh
python3 -B tests/cpu/test_static_coverage.py
python3 -B tools/static_coverage.py "$REFERENCE" "$INVENTORY"
```

Both JSON inputs need the same lowercase `sha256` and byte `size` of
the executable range. Give each its own loaded `base`. The tool compares
offsets so the bases can differ. Use integer addresses and counts.

| File | Additional fields |
| --- | --- |
| `REFERENCE` | Positive `first` and `last` frame numbers, `instructions` as `[pc, visits]` pairs. Supply `functions` only for independently counted function entries in the same window. |
| `INVENTORY` | Arrays of instruction addresses named `discovered`, `lowered` and `emitted`. Each must be a subset of the previous one. Include `runtime_reachable` only with separate execution evidence. |

For each population the tool ranks sites by observed visits, breaking
ties by offset. It keeps enough sites to cover at least 99% of in-range
visits. Each percentage uses the retained visit count as its denominator.
`excluded_weight` counts visits outside the image. An emitted instruction
may be inside a block and have no dedicated entry. Missing runtime evidence
appears as unknown.

### Use a previously recorded N0 trace

With NumPy and Capstone 5 installed, the [N0 reader](../../tools/static_coverage_n0.py)
can recover retired instruction prefixes from a raw recording. A reduced
block profile loses partial-prefix information. The current live launcher
rejects N0 collection.

```sh
python3 -B tests/cpu/test_static_coverage_n0.py
python3 -B tools/static_coverage.py "$REFERENCE" "$INVENTORY" --rx "$RX" --n0 "$RUN"
```

Use the exact extracted RX bytes and a reference with `executable_sha256`
matching the recording's `inputs.json` image. Omit `instructions` in this
mode. The reader derives visits from the recorded window. If the test
exits 77, a required Python package is missing. A generated worker cache
by itself cannot supply this evidence.

## Compare scalar forwarding

Build the [graph fixture](../testing/CPU.md#generated-programs-and-services)
in Release with `PS5_ARM_MEMORY_STATS` and `PS5_ARM_MEMORY_SAMPLE` off.
Regenerate the fixture for each compiler using identical test sources.
Under an exclusive benchmark lease on an idle host, alternate the ready
binaries in both orders. For each build use its own path.

```sh
build-fixture/native_graph_test --benchmark-scalars
```

The [benchmark](../../tests/cpu/native_graph.cpp#L1274-L1296) runs
`single`, `interleaved` and `barrier` loops. Each checks the complete
result against checked execution, warms once and reports guest steps
and elapsed nanoseconds on the second run. Compare identical step counts
within each case. Report the order and time per step. These loops isolate
[scalar forwarding](../architecture/CPU_RUNTIME.md#forwarding-scalar-xmm-values).
They do not establish a gameplay speedup.

## Train the host adapter in isolation

[`cpu_pgo.py`](../../tools/cpu_pgo.py) compares Clang profile-guided
optimization of the host adapter on generated CPU controls. Set
`UNICORN_ROOT` to the matching dependency prefix containing
`include/unicorn/unicorn.h` and `lib/libunicorn.a`. Run alone on an idle
Apple silicon host with Xcode.

```sh
python3 -B tools/cpu_pgo.py --unicorn-root "$UNICORN_ROOT" --rounds 7
```

The tool disables FEXCore and automatic training in its own build trees.
It trains on five controls, merges profiles, verifies `Unicorn::run`
activity in `profile.txt` and alternates baseline and optimized runs.
Use `samples.json` to inspect per-process medians in nanoseconds. The
benchmark is part of training. Its results apply to those operations.
[Pretrained guest programs](../architecture/PRETRAINED.md) use separate
image-specific data.
