# Physical Metal runner

For same-repository PRs into master opened and updated by the owner, the
Physical Metal workflow runs on open, reopen and push. Apply one label at a time.

| Label | Work |
| --- | --- |
| `metal-check` | Repeat texture copy and Metal scene readback |
| `metal-photo` | Also launch Animal Well offscreen and save a PNG |
| `metal-video` | Also launch and encode 18 consecutive frames at 12 fps |

The bot posts a new result, folds older results of that kind and removes
the request label. If a job is cancelled before reporting, remove the label
before applying it again. GitHub keeps one active and one pending job across
the repository. A newer request may replace the pending one. Five minutes
limits each executing job. Queue delays are included in the startup measurement.
Keep the VM and worker warm. The target is under 20 seconds to start when idle.

## Trust and coverage

The container runs a single repository runner without default labels, host
mounts or a Podman socket. The job-start hook independently checks the owner,
workflow, event, base and source repository. Keep workflow edits restricted
to trusted maintainers. A persistent runner is sensitive infrastructure.
Never enable arbitrary PR checkouts or fork jobs on it.

A logged-in macOS LaunchAgent initiates a pipe into the container. Its only
accepted input is a 32-character lowercase hex request ID and a fixed mode.
The Mac runs staged programs under a process-group deadline. No game data,
credentials or executable paths come from a PR. Only status, timings and a
relative capture location go back to GitHub. Retrieve files with scp from
the Mac using the reported path. Delete retained captures when no longer needed.

This is a smoke test of staged binaries. The client checks the Git blob IDs
of their tracked compilation inputs against the PR head. A changed dependency
fails the check until a trusted operator rebuilds and restages. Build flags,
new sources and link changes still need ordinary CI. Captures always use
the trusted reference runtime and the Mac's private game and shader library.

## Installation

1. On Apple silicon install Xcode command line tools, Podman and ffmpeg.
   Start the rootless Podman machine. Use a private directory
   `~/ps5-metal-ci` with mode 0700 and copy this directory to its `runner` subdirectory.
2. Stage trusted Release builds of `texture_copy_test` and `ui_scene_test`
   in `launch`. Generate `manifest.json` from a Makefiles build with
   `python3 manifest.py SOURCE BUILD > manifest.json` before building the image.
   Keep the staged binaries and manifest in sync. Verify both tests locally.
3. From the runner directory build and start the container.

   ```sh
   podman build -t localhost/ps5-metal .
   podman run -d --name ps5-metal --restart=unless-stopped --cap-drop=all \
     --security-opt=no-new-privileges --pids-limit=256 --memory=1g --cpus=1 localhost/ps5-metal
   gh api -X POST repos/coma8765/gta5-port-macos/actions/runners/registration-token --jq .token |
     podman exec -i ps5-metal bash /opt/metal/register.sh
   /usr/bin/python3 install-agent.py
   ```

4. Create the three labels above. Use `metal-check` to verify the deployment.
   Inspect `~/ps5-metal-ci/errors.log` for host errors. After a reboot log in
   and start the Podman machine. The agent retries the connection automatically.
   After a trusted host script update use `launchctl kickstart -k gui/$(id -u)/io.ps5.metal`
   while idle. Image changes require rebuilding and registering a replacement.

## Private reference installation

The reference is e5475d8d with an untrained native ARM64 header built from
the private image. Keep the game in `~/awbench/input.ffpfsc` and its indexed
shader library in `~/awbench/cpu-game-library-599def1` on the Mac. Run
offscreen at 3840 × 2160 with neutral input and silent audio.
This captures a launch and does not assert parity with the separate scripted
gameplay benchmark or send a menu selection.
The installed library covers the neutral launch through frame 980. A longer
run requests an additional shader compiler at frame 981.
The video plays frames 963 through 980 at a fixed rate. It does not
represent measured gameplay speed.

In a disposable checkout of that revision apply capture.patch to use the
existing correctness-only CPU qualification for captures. This retains the
startup tests, cold launches, cancellations and scheduling cases, skipping
the two synthetic throughput benchmarks. Configure a Release build with
PS5_CPU, PS5_SSH_BENCH and PS5_SOURCE_SMEM_COLLECTOR enabled. Set
PS5_STB_VORBIS_FILE to the pinned stb_vorbis.c required by
src/runtime/targets.cmake even for silent audio. Enable PS5_FEXCORE and
PS5_FEX_CHECKED_IR, turn off PS5_CPU_AUTO_PGO and set PS5_ARM_NATIVE_HEADER
to the statically generated header. Build ps5_live and run
`python3 stage.py SOURCE BUILD DESTINATION` from this directory.
Install the resulting directory as `~/ps5-metal-ci/native`. Keep all
title-specific outputs private.
