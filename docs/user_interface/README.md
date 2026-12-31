# macOS user interface

Use **Automatic** for every title. The picker accepts a package or an
extracted folder and opens the same [session window](../../experiments/live/window.mm)
for each. The selected executable and its eligible libraries determine the
ARM64 worker. No game-specific launcher or CPU selector is needed.

## Start the static picker

Follow the [Release build instructions](../../README.md#build-and-test)
with `PS5_ARM_STATIC_LAUNCH=ON`. Static recompilation is opt-in. It needs
the local build tree, toolchain and Python environment with Capstone.
For draws that need compilation, configure the
[shared shader tools](SHADERS.md#shared-shader-tools) first.

Run the app executable from the repository root in the same shell used for
the build. The environment settings below apply to this launch only.

```sh
cmake --build build --target ps5_ui
PS5_EXPERIMENT_ARM_STATIC=1 PS5_ARM_LAUNCH_TIMING=1 \
  build/apps/macos/ps5_ui.app/Contents/MacOS/ps5_ui
```

The optional timing flag forwards `ARM_PREBUILD` and `ARM_LAUNCH` records
to the terminal. Leave `PS5_EXPERIMENT_ARM_COLD` and `PS5_FEX_CHECKED_PLAN`
unset. The ordinary first-touch Release build and the packaged GUI lack
the [local static helper](../../apps/macos/CMakeLists.txt). Setting the
environment flag alone cannot add it.

If you already have a separate build with a trusted pretrained ARM64
program, start its picker with static selection unset and use the same
**Automatic** flow. Pretraining is a build choice. The picker offers no
training switch. Standalone execution through FEXCore or Unicorn is
deprecated. The current static build still requires both for checked fallback.

## Inspect and launch a source

1. Click **Open…** and select a source you are authorized to use. The picker
   runs **Inspect** automatically. Use **Check** for static launch blockers.
   To try this without a game, select the generated `build/fixtures/A`.
2. Leave **Automatic** selected. The picker locks this mode for folders and
   static launches. **Prepare** checks startup without guest execution. It
   does not compile the selected worker.
3. Click **Launch**. The [runner](../../apps/macos/Runner.mm) sends the
   selection and entry digest to the static helper. It compiles and signs
   the worker or reuses a verified one, then starts the session window.
   Reuse still requires [runtime admission](../architecture/STATIC_COMPILATION_ARCHITECTURE.md#runtime-admission).
4. Click **Stop** or close the session window. Wait for the worker to exit.
   Review the stop reason in the details pane. Reopen the source if the
   picker cleared it. **Return to Picker** clears an idle selection.

For an extracted update, select the parent containing **one** matching
pair of folders. The [loader](../../src/content/directory.cpp) recognizes
`<titleId>-app0` with `<titleId>-app0-patch0-union`, or `app0` with
`patch0-union` or `app0-patch0-union`. Patch files take precedence over
the base. Select the base folder directly to use the original files.

## Session controls

Focus the session window. Losing focus releases held keys. The actual
effect of an input depends on the game.

| Input | Action |
| --- | --- |
| Arrows or WASD | Move |
| Space, Return or Z | Confirm or jump |
| X | Back |
| C or V | Additional actions |
| Escape | Options |
| **Pause** / **Resume** in the picker | Suspend or resume the worker. Deadlines still apply. |

The overlay shows presentation FPS, CPU and GPU timings, shader stalls
and the submitted frame number. Occlusion can prevent presentation while
submissions continue. Record the furthest visible state and the response
to input separately. A worker cache hit, a rendered frame and a playable
session are different observations. See [restart checks](SHADERS.md#cold-launch-and-warm-restart).

## If launch stops

| Symptom | Next check |
| --- | --- |
| **Live startup unavailable** | Check that CPU support and testing are enabled in the local build. |
| `static_preparation_unavailable` | Verify the static build option, local Python environment and build tree. |
| **Source changed. Open it again.** | Repeat [inspection](../../apps/macos/README.md#source-selection) against the intended source. |
| A shader tool or index error | Follow the [compiler diagnostics](SHADERS.md#diagnose-a-miss). |
| An unsupported operation or launch limit | Record the first blocking reason and revision. Keep private paths, captures and logs out of [public reports](../SECURITY.md). |

## Try the controls without a game

On a Metal desktop running macOS 14 or newer, choose **Diagnostics → Start Interactive Scene**.
Use WASD or the arrow keys to move the marker. Hold and release Space to
change its size and color. The [generated scene](../../apps/macos/README.md#interactive-scene-diagnostic)
has its own shortcuts and never opens the selected game. Use the
[desktop checks](../../README.md#generated-interactive-desktop-checks)
for repeatable input and presentation checks.

## Replay a capture

Choose **Open Capture…** for an existing PS5G capture or PS5S submission.
Use **Previous**, **Next** or the slider to navigate a multi-frame capture.
The caption follows the last confirmed display. If a replacement fails
validation, the previous capture remains available. Replay preserves the
selected startup source and provides offline evidence only.

To exercise navigation on an active Metal desktop, use the CPU-enabled
test build. This records a generated three-frame capture in a fresh
temporary directory and checks navigation and rejection of an invalid
replacement.

```sh
cmake --build build --target ps5_ui gpu_record
run=$(mktemp -d) &&
  build/experiments/gpu/gpu_record build/draw M "$run/m.ps5g" > "$run/m.rgba" &&
  build/apps/macos/ps5_ui.app/Contents/MacOS/ps5_ui --smoke-replay "$run/m.ps5g"
```

For headless decoding and diagnostics, build `ui_replay_test` and run
`macos.replay` with [CTest](../testing/README.md).

For a directory of ordered submissions, use the
[GPU replay guide](../testing/GPU_REPLAY.md). It includes a generated
frame and explains how to compare render results.
