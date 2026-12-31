# Capture and replay GPU submissions

Use `gpu_replay` to inspect a submission stream and test changes to a decoder
or renderer against the same inputs. For a PS5G capture or one PS5S submission,
the [picker](../user_interface/README.md#replay-a-capture) also offers visual replay.
Neither kind of replay verifies that a live game presented a frame.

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
