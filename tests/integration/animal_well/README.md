# Animal Well integration test

> **Historical title-specific diagnostic.** The private harness below exercises
> a legacy launch mode. Use [Automatic](../../../docs/user_interface/README.md#start-the-static-picker)
> with the static ARM64 worker for this game and all other titles.
> See [testing](../../../docs/testing/README.md) for generated checks.

Run from the repository root on a Metal-capable Mac. Use the signed Release
`ps5_live` build with the private SMEM collector, a local game image, a matching
version 2 shader library, and a trusted local shader export workspace.
[Build and launch notes](../../../docs/legacy/plan/animal-well-mvp/EXECUTION.md)
describe the real-time path. The test uses silent audio and a virtual pad.
It never needs a connected controller. Keep the game, shader packs, receipts,
logs, and captured images outside version control.

```sh
python3 -B tests/integration/animal_well/run.py \
  --binary build/ps5_live --image "$GAME_IMAGE" --library "$SHADER_LIBRARY" \
  --exporter "$SHADER_WORKSPACE" --output "$NEW_RUN_DIR" --video
```

Use a new output directory. The runner creates a private shader worker and
copies the seed cache. It needs several GB of disk and may take tens of
minutes. The default deadline for the guest is 7,200 seconds. Use
`--timeout SECONDS` to change it. The exporter may be a prepared
`progression/shaders` directory or a prior compatible exporter. It must
provide the handoff scripts and tool directories listed in `shaders.py`,
the historical reference bundle, and `metal-cache.conf` containing absolute
paths to the cache tools and seed cache on the first two lines.
`--cache DIR` overrides the seed. The runner executes the supplied tools.

## Coverage

* The default run retires 3,020 live submissions. Use `--frames 965` for a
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
* Frame 1899 checks the starting flower before gameplay input. At least
  10% of its central 192×144 pixels must reach 48 in an RGB channel.
  Shorter runs and routes with earlier gameplay input skip this check.
* The process exits nonzero on a failed check. Inspect `report.json`,
  `guest.json`, `live.log`, `inputs.json` and the shader worker log.
  The audit checks completion and source integrity, Metal frame order and
  clocks, reference readbacks, receipt-bound actions, button release and
  readback integrity. Frame timings include waiting for shaders, controls
  and recording. Passing the input checks proves delivery only. Review
  the resulting images for visibility and movement.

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

Run the asset-free tests with `python3 -B tests/integration/animal_well/test_runner.py`
or CTest's `integration.animal_well.runner`.
