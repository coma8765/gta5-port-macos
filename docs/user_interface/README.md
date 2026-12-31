# macOS user interface

After the [Release build](../../README.md#build-and-test), open the launcher
from the repository root. Keep the app in the build tree so it can find
its workers and fixtures.

```sh
cmake --build build --target ps5_ui
open build/apps/macos/ps5_ui.app
```

## Try the controls without a game

On macOS 14 or newer with Metal, choose **Diagnostics → Start Interactive Scene**.
A separate window opens with a generated marker. The launcher keeps the
current source selection.

| In the generated scene | Expected result |
| --- | --- |
| Use WASD or the arrow keys | The marker moves. |
| Hold and release Space | The marker changes size and color, then returns to its original appearance. |
| Press ⌘P | Pause or resume the scene. |
| Press ⌘R | Restart the scene. |
| Press ⌘I | Toggle the performance overlay. |
| Press ⌘. or click **Stop** in the launcher | End the scene and wait for the final report. |

See the [scene diagnostic](../../apps/macos/README.md) for controller
bindings, optional audio and an automated launcher check.

## Inspect and launch a source

1. Click **Open…** and select a local package or extracted folder you are
   authorized to use. The picker runs **Inspect** automatically. To try
   **Check** with a generated input, open `build/fixtures/A` and review
   the reported launch blockers.
2. For a validated source in a live build, choose **Automatic**. Use
   **Prepare** to check startup without executing guest code, or **Launch**
   to open a separate session window. Folders and static launches use
   Automatic. The [staged diagnostic](../../apps/macos/README.md#staged-diagnostic-viewport)
   uses the embedded viewport for supported packages.
3. Click **Stop** or close the session window. Wait for the worker to exit
   before launching again. **Return to Picker** clears an idle selection
   when available.

If the picker shows **Live startup unavailable**, check that the build has
CPU support and testing enabled. If the selected executable changed, open
the source again to [repeat inspection](../../apps/macos/README.md#source-selection).

## Replay a capture

Choose **Open Capture…** for an existing PS5G or PS5S recording. Use
**Previous**, **Next** or the slider to navigate a multi-frame capture.
The caption follows the last confirmed display. See the
[offline replay example](../../README.md#offline-capture-replay) for a
generated three-frame capture and the [testing guide](../testing/README.md)
for launcher checks.
