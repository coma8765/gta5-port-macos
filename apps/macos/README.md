# Interactive scene diagnostic

Run the macOS launcher on a desktop with Metal and macOS 14 or later. Choose
**Diagnostics → Start Interactive Scene**. To hear a short chime on each new
action, enable **Diagnostics → Generated Action Sound** before starting.
Sound defaults to off.

The launcher starts a generated scene in a separate window. It uses the same
Pad service and Metal presentation path as the application adapters. It never
opens the selected image or a capture. Starting the scene clears the replay
view and leaves the launcher's source selection intact.

| In the scene window | Control |
| --- | --- |
| Move the marker | WASD, arrows, left stick or D-pad |
| Change its size and color | Hold Space or a controller face button, release to restore |
| Pause or resume | Command-P |
| Restart the scene | Command-R |
| Toggle the performance overlay | Command-I |
| Toggle full screen | Control-Command-F |
| Stop the scene | Command-period, Command-Q or close the window |

You can also click **Stop** in the launcher. The launcher waits for the
worker's final report before allowing another launch. Its details pane shows
the generated session's submission, completion and confirmed presentation
counts. The rates describe this diagnostic only.

## Verify the launcher

From the repository root, with a Release build configured in `build`, run

```sh
cmake --build build --target ps5_ui
build/apps/macos/ps5_ui.app/Contents/MacOS/ps5_ui --smoke-interactive
```

Keep the desktop available to both windows. This check starts a silent scene
through the Diagnostics menu, requests cancellation through Stop, then starts
a new worker with scripted input. It requires a cancellation acknowledgement,
movement, action, release, at least 120 confirmed presentations and positive
frame timing measurements. Exit 77 means display or device coverage is
missing. A passing report identifies `source` as `generated` and `executed`
as false. Verifying input in an original application requires a separate live
run.

## Source selection

**Open…** uses the same `ps5run inspect SOURCE --json` worker as the CLI.
Cancelling the panel preserves an existing selection. Inspect and Check
accept packages and extracted folders. In a live-enabled build, a validated selection enables
**Prepare** and **Launch**. Both source types use the common session (#888).
Folders select Automatic and disable staged modes. Prepare runs
`ps5_live SOURCE --prepare-session`. Automatic launch runs
`ps5_live --window SOURCE --auto`.

By default, inspection validates the entry module under the normal read
budget and adds `executable_sha256` to its local report. The picker passes
this digest to the selected worker. The worker checks the bytes it loaded
before guest execution. Replacing a folder’s `eboot.bin` or changing the
executable in a package reports `selected_executable_changed` and requires
a new selection. Whole-image and provider checks still apply.

Explicit first-touch (`PS5_EXPERIMENT_ARM_COLD=1`) and static
(`PS5_EXPERIMENT_ARM_STATIC=1`) launches use the same check.
With static selection off, `PS5_EXPERIMENT_ARM_COLD=0` omits the digest
from the inspection report. A first-touch worker rejects this setting
for guest execution.

**Stop** cancels the worker and revokes updates for that generation.
If you stop, close the session window or encounter a launch failure,
the picker waits for process exit and for outstanding Metal work to
finish. **Return to Picker** clears an idle selection. Details preserve the
original failure reason. Compiler jobs and guest mappings stay with the
worker that owns the launch.

Run the generated tests with

```sh
cmake --build build --target ui_selection_test ui_display_drain_test
ctest --test-dir build -R '^macos[.](selection|display_drain)$' --output-on-failure
```

The selection test packages two synthetic fixtures, checks SHA-256 against
Python and exercises cancellation, replacement, stop and restart through
the real runner with a simulated loading thread. A live-enabled build also
checks the actual preparation worker for both package and folder inputs,
including rejection of a mismatched entry digest. The offscreen test holds
a viewport copy across Stop while using the Metal executor. It skips on
hosts without a Metal device. Neither test requires a private image. Live
restart and visible playback remain separate checks (#920).

## Staged diagnostic viewport

**Automatic → Launch** opens the common session window. For the embedded
runtime viewport, choose **Staged launch diagnostic** with a supported image.

Each staged launch uses a fresh shared mapping. Click
the viewport for keyboard or controller focus. Pause and Resume suspend
and resume the worker. Wall-clock limits still apply. Stop or close the
window to cancel. Launch again after the worker exits to start fresh.

The worker publishes frozen PS5S submissions with registered video
addresses. Two slots bound outstanding work. The renderer must produce
the surface selected by the validated flip on the viewport's Metal device.
A slot stays occupied until GPU completion, a successful drawable copy,
a positive presentation timestamp and executor retirement. Cancellation
abandons unacknowledged textures. The caption reports presentation FPS,
p95 drawable intervals, host decode and encode time, GPU execution time
and outstanding queue depth at presentation.

The bounded runtime still stops at its first verified submission boundary.
An unsupported command, absent registration or mismatched final target
cannot earn display credit. No generated content replaces missing guest frames.

### Generated verification

In a Release build with testing enabled, run on an unlocked desktop.

```sh
cmake --build build --target runtime_desktop
```

This uses a separate generated worker with the launcher's runner, input
mapping, submission queue, executor and viewport. The small panel leaves
the user's app active. The first session pauses, resumes and cancels with
a key held. The second starts neutral, moves via keyboard and presses a
button via a software GameController profile. Disconnecting the profile
releases the button. Success requires 120 consecutive presentations,
a peak of two in flight and release of both sessions. The test never
opens a guest image or reads pixels back to the CPU. Headless
`macos.runtime_fixture` uses simulated receipts and earns no display credit.
