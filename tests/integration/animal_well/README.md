# Animal Well integration diagnostic

For current game launches use [Automatic](../../../docs/user_interface/README.md#start-the-static-picker)
with static ARM64 recompilation or a matching pretrained program.
The [private runner](run.py) still invokes `--execute-launch --experimental-realtime`
with silent audio, a virtual pad and compact readbacks. It tests a specific
recorded route. It cannot qualify the picker, audio, live presentation or
another title. Keep its frame numbers and reference images in tests.

Run the asset-free checks from the repository root before investigating a
receipt, input or video issue. They need no guest or Metal device.

```sh
python3 -B tests/integration/animal_well/test_runner.py
```

The corresponding CTest is `integration.animal_well.runner`. To compare
existing captures without driving the guest, use [ordered Metal replay](../../../docs/testing/METAL.md#compare-against-the-next-live-input).

## Reproduce a private diagnostic

Use a Metal-capable Mac, an authorized image, a matching version 2 shader
library and a trusted export workspace. Set `WORKER` to a signed Release
worker for the selected image. The runner starts this executable directly.
It does not invoke the picker or select a worker. The static build's unbound
`build/ps5_live` is insufficient. For this diagnostic add
`-DPS5_SOURCE_SMEM_COLLECTOR=ON` when configuring the
[static build](../../../README.md#build-and-test). Alternatively, set
`PS5_PRIVATE_SMEM_COLLECTOR` to a compatible reviewed prefix.
The [build](../../../src/runtime/targets.cmake) rejects enabling both.
After building, prepare the matching worker.

```sh
WORKER=$(python3 -B tools/arm_prebuild.py --build-dir build --source "${GAME_IMAGE:?set GAME_IMAGE}")
```

Keep game files, shader packs, receipts, logs, caches and video outside Git.
Set the library, exporter workspace and new run directory before launching.

```sh
python3 -B tests/integration/animal_well/run.py \
  --binary "${WORKER:?prepare a matching worker}" --image "$GAME_IMAGE" --library "$SHADER_LIBRARY" \
  --exporter "$SHADER_WORKSPACE" --output "$NEW_RUN_DIR" --video
```

Use a new output directory. The runner creates a private shader worker and
copies the seed cache. It needs several GB of disk and may take tens of
minutes. The default deadline for the guest is 7,200 seconds. Use
`--timeout SECONDS` to change it. The exporter may be a prepared
`progression/shaders` directory or a prior compatible exporter. It must
provide the handoff scripts and tool directories listed in [shaders.py](shaders.py),
the historical reference bundle, and `metal-cache.conf` containing absolute
paths to the cache tools and seed cache on the first two lines.
`--cache DIR` overrides the seed. The runner executes the supplied tools.

## Coverage

* The default run requests 3,020 submissions. Use `--frames 965` for a
  menu smoke test. Qualification runs first. New Game is selected only at
  the checked menu in submission 963, even with a visible intro.
* The full run interacts with Circle at 1900 and taps Cross at 1910 and 1920. It tries jump-right at
  1930, 1960 and 1990, then Right at 2050 and 2270. Requests use the first
  changed nonblack frame at or after each target. Each directional hold lasts
  24 retired submissions. A shorter frame limit omits late actions.
* Repeat `--action FRAME:ACTION` to replace the default plan. Use `circle`
  for interaction (held until the next decision), `cross`
  for a tap, `hold-cross`, `left` or `right` for a 24-frame hold, and
  `jump-right` for a Cross tap combined with a Right hold. Use `wiggle` to
  alternate Left and Right every four frames for 24 frames, starting left. Use
  `--action 1950:right --action 2270:right` to reproduce the Right-only route.
* Frame 1899 checks the starting flower before gameplay input. The [audit](audit.py)
  requires at least 2,764 pixels in a 192×144 region over the flower to
  reach 48 in an RGB channel.
  Shorter runs and routes with earlier gameplay input skip this check.
* The process exits nonzero on a failed check. Inspect `report.json`,
  `guest.json`, `live.log`, `inputs.json` and the shader worker log.
  The audit checks completion and source integrity, Metal frame order and
  clocks, reference readbacks, receipt-bound actions, button release and
  readback integrity. Frame timings include waiting for shaders, controls
  and recording. Passing the input checks proves delivery only. Review
  the resulting images for visibility and movement.

### Check a missing action

The runner waits for `RT_DECISION N`, validates the sequence, queue 1
and matched status in `observations/N/registration.json`, then atomically
publishes `step-control`. It binds the action to the hash of the exact
receipt bytes. Compare the planned action with `inputs.json` and the pad
release in `live.log`. Keep the receipt unchanged. A changed readback
may arrive later than the requested frame.

## Timestamped video

Install FFmpeg with libx264 and ffprobe for `--video`. This writes
`flow.mp4` alongside the test report. To convert existing captures without
running the game again, choose a new output filename and run

```sh
python3 -B tests/integration/animal_well/video.py \
  --run "$EXISTING_RUN" --output "$NEW_VIDEO.mp4" --speed 1
```

The video is silent. The footer shows the original sequence and elapsed
milliseconds from the first monotonic Metal retirement. Variable frame
timestamps preserve real delays, including stalls. Missing images hold the
previous capture. A logged transition to black starts a black interval.
A run that omitted the intro cannot reconstruct it. Use `--speed 10` for
tenfold playback with original elapsed milliseconds in the footer.
The exporter checks the output packet timestamps with ffprobe.
