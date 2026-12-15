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
