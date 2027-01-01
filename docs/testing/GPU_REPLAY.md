# Capture and replay GPU submissions

Use `gpu_replay` to inspect a submission stream and test changes to a decoder
or renderer against the same inputs. For a PS5G capture or one PS5S submission,
the [picker](../user_interface/README.md#replay-a-capture) also offers visual replay.
See [GPU architecture](../architecture/GPU_RUNTIME.md) for how a live
submission reaches the screen. Neither kind of replay verifies that a
live game presented a frame.

## Generate a known frame

From the repository root, use the [Release test build](../../README.md#build-and-test)
on a Mac with Metal. This example needs no game or saved state.

```sh
cmake --build build --parallel 4 --target gpu_replay gpu_stream_fixture gpu_offline_analysis_test
ctest --test-dir build --parallel 1 --no-tests=error --output-on-failure \
  -R '^gpu[.]offline[.](analysis|stream)$'

gpu=build/experiments/gpu
run=$(mktemp -d) &&
  "$gpu/gpu_stream_fixture" "$run/captures" display &&
  "$gpu/gpu_replay" "$run/captures" --analyze-all > "$run/analysis.jsonl" &&
  "$gpu/gpu_replay" "$run/captures" --render --output "$run/frames" > "$run/render.jsonl"
```

Expect two tests. A skipped stream test leaves Metal rendering unverified.
The [display fixture](../../tests/gpu/offline_stream.cpp) produces one
registered flip. Check `$run/frames/frame-1.png` for a red 320 × 180 image.
The [stream test](../../tests/gpu/offline_stream.py) checks the corresponding
RGBA checksum and all 57,600 nonblack pixels.

## Record an optional private stream

Use only trusted local inputs. Keep captures, logs, shader exports and images
outside Git. In the [static build environment](../../README.md#build-and-test),
set `SOURCE` to an authorized local source. Start before the first submission
of interest so the stream includes earlier writes and register bindings.
The [prebuild helper](../../tools/arm_prebuild.py) selects the signed ARM64
worker and forwards the arguments after `--launch` to **Automatic**.

```sh
umask 077
run=$(mktemp -d) &&
  python3 -B tools/arm_prebuild.py --build-dir build --source "${SOURCE:?set SOURCE}" \
    --launch --auto --gpu-capture-dir "$run/captures" > "$run/live.log" 2>&1
```

This diagnostic runs headlessly. A service or shader failure can stop it
before any submission. Check the log and keep `stream.ps5gpu`, the numbered
directories and any `rejected.ps5gpu` together. Use the two `gpu_replay`
commands above on this directory. Choose a new output directory for each render.
The [capture options](../../experiments/live/scoped_live.hpp) exclude combining
`--gpu-capture-dir` with `--capture-submission` or `--stop-after-first-submission`.

## Read the results

- `--analyze-all` inventories inputs without executing submissions. Check
  `analysis.findings` and `analysis.label_dependencies` even on a zero exit.
  `retired_at_capture` describes the original submission.
- `--render` replays in order. Check the exit status and the final
  [summary](../../experiments/gpu/offline_stream.cpp) for `failed_inputs`,
  `submissions` and `frames`. A synchronization command can write memory
  without producing an image. Compare `writes[].crc32` and `image.rgba_crc32`
  across runs. PNG numbers count images.
- A `rejected_attempt` is separate from the submitted work. A replay result
  of `reproduced` confirms the same failure stage and reason. Investigate
  `mismatch` or `missing_evidence` before drawing conclusions.
- Treat `gpu_capture_incomplete=1`, `capture_limit`, `missing_prefix` or
  `unfinished_capture` as incomplete evidence. A [deferred compute job](../../experiments/live/scoped_stream.hpp)
  can end recording while the live session continues.

## Find the first missing dependency

Match `queue_id` and `sequence` across runs before comparing packets.
The one-based `index` counts submissions in this recording. A capture that
starts later can assign a different index to the same queue event.
Compare packets, descriptors and inputs as well. Repeated dispatches may
reuse one shader body. Recorded timestamp writes can vary between runs.

1. Read `control.events` for predicates, indirect lists and flip requests.
   The scanner can inspect both branches. Check `control.truncated` and
   individual event errors before interpreting a missing event.
2. Inspect [dispatch candidates](../../experiments/gpu/offline_analysis.cpp)
   under `analysis.diagnostic_dispatches`. A true `static_inputs_validated`
   records a decoder check. Actual branch decisions, writes and
   data-dependent bounds still need execution.
3. To isolate one direct dispatch, use `--probe-dispatch INDEX WORD_OFFSET`.
   Supply its zero-based `packet_offset` in 32-bit words. The probe uses
   captured inputs and cannot reconstruct earlier dispatch results.
4. Use `--probe-compute INDEX` for ordered writes within one submission.
   It can check earlier graphics records for a synchronization-only prefix.
   To include earlier producers, replay the intact stream with `--render`.

Try the [generated compute case](../../tests/gpu/offline_stream.py)
after building the targets above.

```sh
gpu=build/experiments/gpu
run=$(mktemp -d) &&
  "$gpu/gpu_stream_fixture" "$run/compute" compute &&
  "$gpu/gpu_replay" "$run/compute" --analyze-all &&
  "$gpu/gpu_replay" "$run/compute" --probe-compute 1 &&
  "$gpu/gpu_replay" "$run/compute" --render --output "$run/frames"
```

Expect two dispatches and one barrier in the probe. Compare its ordered
`writes` with the render result. Only the render should produce a frame
from `display_memory`. A registered flip can still point at a black image.
Check `nonblack_pixels`, the selected slot and the last writer to that
allocation. A missing producer, stale display registration or unavailable
clock sample warrants a fresh capture starting earlier.

For draw manifests, compiled shader pairs, attachment comparisons and
shared-memory tracing, continue with [Metal diagnostics](METAL.md).
