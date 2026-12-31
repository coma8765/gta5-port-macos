# Measuring startup and frame completion

Use [the generated Automatic run](README.md#generated-startup-run) to
check a new static build. The tools below answer more specific questions
about prepared programs and fixed workloads. They require private inputs
only when collecting live evidence. Keep the inputs, paths, raw output and
generated files outside Git.

| Question | Tool | What a successful run establishes |
| --- | --- | --- |
| How long does the selected static worker take to reach a graphics packet? | [First submission](README.md#time-the-prepared-worker) | One validated packet before dispatch |
| How repeatable is startup with a linked program? | [Session benchmark](#measure-a-pretrained-program) | Fresh process times with verified native work |
| Does a menu render the same way on restart? | [Menu matrix](#check-six-menu-runs) | Matching offscreen images at known flips |
| Does a fixed offscreen workload meet a frame deadline? | [SSH benchmark](#interpret-a-prepared-ssh-run) | Guest and GPU completion intervals |

Only a display receipt demonstrates presentation. Follow the
[UI checks](../user_interface/README.md) to verify visible output and input.

For timed startup and SSH runs, [preflight](../../tools/ssh_bench.py)
requires a native Apple silicon shell, AC power, Low Power Mode off and
more than 4 GiB free on the working volume. Exit 75 indicates a busy
benchmark lock or a competing `ps5_live` process. Check the message and
retry on an idle host.

## Measure a pretrained program

Use [a pretrained Release build](../architecture/PRETRAINED.md#link-and-launch)
for [session_bench.py](../../tools/session_bench.py). The collector reads
the native header settings from CMake and runs the linked `ps5_live` directly.
The generic executable in a static build has no selection attached.

1. Use a fresh build directory. In the pretrained CMake command, replace
   the wheel and source archive arguments with
   `-DPS5_OPTIMIZED_UNICORN=OFF -DUNICORN_ROOT=/absolute/checked/unicorn`
   and `-DFEX_ROOT=/absolute/checked/fex`. Both prefixes must contain
   compatible checked libraries. The collector hashes the archives at
   the cached paths. [Automatic dependency selection](../../experiments/cpu/optimized.cmake)
   can link a different library from the one at the cached path. Check
   the selected paths at configure time. Regenerate the headers after
   generator changes and rebuild.
2. Set `BUILD` to the matching build directory, `REVISION` to the full
   commit used to build it, `SOURCE` to an authorized input and `PRIVATE`
   to an existing private directory. Record the generator arguments, input
   digests and tool versions in a private, nonempty `recipe.txt`.
3. Choose a new output path. The collector takes its own exclusive
   benchmark lock. Use `--wait` to set a limit in seconds for acquiring
   the lock. This option does not wait for other workers to exit.

```sh
umask 077
python3 -B tools/session_bench.py --single --native-recipe "${PRIVATE:?}/recipe.txt" \
  "${BUILD:?}" "${REVISION:?}" "${SOURCE:?}" "$PRIVATE/startup" &&
  python3 -B tools/session_report.py --single "$PRIVATE/startup" > "$PRIVATE/startup.json"
```

The default is one warmup followed by three measurements. The
[reporter](../../tools/session_report.py) rechecks the logs against
`results.json`. Keep each numbered directory. For an interrupted series,
inspect `progress.json` and report the first failed check. A partial series
cannot establish a median.

For a current single-input candidate, check each run, including warmup,
against the [coverage rules](../../tools/arm_runtime_criteria.py).
The final engine must show owner execution, zero rejected validations and
at least 98% of guest instruction charges from precompiled code. Measured
runs require a CPU qualification cache hit. The first packet must have
the same length throughout. Report the startup median and range. Zero
retired submissions and zero rendered frames are expected at this stop.

A direct header works with `--single`. Two-input collection requires a
registry and two distinct sources. For a revision comparison, match the
host boot session, workload, options, graph version and recipe. The two
older baselines pinned by the collector use different graph formats from
v2. Report absolute measurements when the checker rejects a comparison.
If a separate `menu.json` lacks host presentation timestamps, leave
presentation FPS unknown. GPU intervals and submission counts cannot
supply that clock.

## Check six menu runs

The [menu matrix](../../tools/session_matrix.py) is a regression for
Animal Well and The Pathless. It uses a scoped diagnostic session and
offscreen readback. Use a fresh build with a matching registry, no existing
`.cpu-qualification` and a shader library compatible with both inputs.

For each title, supply three increasing positive flip numbers separated by
commas, such as `10,20,30`. Supply independently reviewed P6 images named `menu.ppm`, `navigation.ppm` and
`confirmation.ppm` in its reference directory. Each must be nonuniform
and distinct within that set. The titles must have different reference sets.
Run from the repository root.

```sh
python3 -B tools/session_matrix.py --build "${BUILD:?}" --shader-library "${LIBRARY:?}" \
  --animal "${A:?}" --animal-flips "${A_FLIPS:?}" --animal-reference "${A_REFS:?}" \
  --pathless "${B:?}" --pathless-flips "${B_FLIPS:?}" --pathless-reference "${B_REFS:?}" \
  --output "${PRIVATE:?}/menus"
```

The first A → B → A sequence requests fresh CPU qualification. The second
reuses qualification from the third run. This distinction describes the
CPU checks only. Record shader cache state separately. If indexed tools
are needed, pass all three absolute executable paths using
`--indexed-first-draw`, `--indexed-spirv-val` and `--indexed-translate-stage`.
For extended shader libraries, pass `--shader-exporter DIR` with a trusted
exporter. Compare each `report.json` with its `session.log` and captured images.
Check for `menu_probe_complete`, positive `automatic_flips` for Animal Well
and positive `shared_indexed_flips` for The Pathless. Both require zero
`specialized_attempts` and `cpu_feedback_draws`. Investigate the first
differing flip before updating any reference.

## Interpret a prepared SSH run

[ssh_bench.py](../../tools/ssh_bench.py) measures a fixed offscreen sequence
with scripted input, silent audio and known image hashes. It requires an
authorized, prepared Mac. The dedicated `PS5_SSH_BENCH` bundle and
[static selection](../../src/cpu/targets.cmake) are mutually exclusive.
Keep this workload separate from normal Automatic launches.

```sh
python3 -B tools/ssh_bench.py "${BENCH_HOST:?}" --runs 2 --within-ms 33
```

- The default run covers 1,803 frames with 30 warmup frames. The time
  threshold classifies measured intervals without changing playback.
  Compare equal windows and matching runner, shader and input identities.
- Check `results.json` and each run's `summary.json`. The live engine must
  log `CPU_BACKEND native-arm64` and a single admission marker. Flag any
  competing runner reported by `peak_other_runners`.
- Frame completion is the later of guest return and GPU retirement.
  Calculate intervals between consecutive completions. GPU work can overlap
  host waits. Adding the two durations would double-count that overlap.

## Check the reporting tools locally

These tests use synthetic data and local controls. They require no remote
host, private images or benchmark window.

```sh
python3 -B -m unittest tools.test_session_bench tools.test_session_report \
  tools.test_ssh_bench
python3 -B tools/test_session_matrix.py
```
