# Physical M1 Pro runner (inactive)

[macOS checks](../workflows/macos.yml) uses GitHub-hosted runners for every
event. Builds, tests and benchmarks run on `macos-26`. The `ENABLE_M1_CI`
variable and the `metal-check`, `metal-photo` and `metal-video` labels no
longer schedule work. CI does not collect physical GPU frame samples.

<details>
<summary>Archived workflow and runner setup</summary>

The macOS workflow builds same-repository owner PRs against master on the
physical M1 Pro. The Mac independently verifies the open PR and active run,
then fetches the exact PR head by SHA. Other PRs, master pushes and manual
runs use macos-26. Hosted PR builds use GitHub's simulated merge.

One runner registration and a synchronous host worker serialize builds,
Metal and previews. Ninja can use six compiler processes inside a build.
The physical job limit is five minutes, excluding queue time. Superseding
a PR run cancels its Actions jobs. A native operation already in progress
can finish before the worker accepts another request.

Build publishes the CLI and `metal-<PR head SHA>`. Hosted builds also upload
the GUI directly. M1 sends a zstd patch against the CLI. Publish GUI restores
the original ZIP on Linux and verifies its SHA-256 and ZIP integrity before
publication. The M1 frame job may reuse a staged CLI only after verifying
the published digest. The host repeats that verification and checks signing.

The sandbox runs the physical test manifest with a single CTest worker.
The verification job requires every named test to pass and checks evidence
of both native execution and simulated fallback. Only then does hosted
Test subtract the physical partition. The capability test runs on both.
Coverage lists native-only exclusions when the instrumented capability
probe proves that only checked fallback works on the VM.

On the M1, the test archive is staged in Podman under the run ID and SHA. A separate
physical job verifies its digest and publishes it after Metal, even when
Metal fails. Benchmark can start as soon as Build finishes. The single
hosted Test job waits for publication. Rerun the full workflow if the
runner was replaced or the staged archive expired.
The Test job maps the physical build's source path to the matching Git
checkout, restores the build path and runs CTest with one worker.
Benchmark stays on macos-26 and measures synthetic ARM64 startup
using the published CLI. On hosted VMs without JIT write protection, it
checks that startup refuses execution and reports timing as unavailable.
The physical Metal job downloads the published probes after Build.

## PR measurements

After test archive publication, the M1 runs the published PR CLI and a
separate CI build of the exact master SHA from the run. The host caches
one master source archive by commit outside the compiler sandbox. It still
builds the CLI and executes the full frame window for each comparison. Both use neutral
offscreen Animal Well sessions with the default CPU path of each build.
The measured window is frames 963–980. The first frame is sampled outside
that window for correctness qualification. Only numeric timings leave the
private sandbox. Neither package contains the game or private shaders.

The frame report shows engine time (CPU runtime), elapsed guest execution
including services (CPU full) and GPU command-buffer time. CPU full excludes
the renderer. These intervals may overlap. Do not add them to estimate FPS.
The report shows signed PR minus master changes. Missing measurements stay
blank on failure. When a matching master workflow exists, successful jobs
on matching runner labels also get queue and execution deltas.

The hosted coverage job runs after Test. It builds master and the PR
separately with LLVM instrumentation and PGO disabled. Both use the same
single-worker selection logic as Test. A mapped production line counts as
covered if any instrumented binary executed it. Changed coverage includes
only mapped lines added or modified in the PR tree relative to master.
The coverage artifact lists missed lines per changed file. Failed instrumented
tests keep the job red and mark any available counts partial.

## Preview requests

For same-repository owner PRs into master, apply one label at a time.

| Label | Request |
|---|---|
| `metal-check` | Run texture copy and scene readback again |
| `metal-photo` | Also launch the CI CLI and save frame 963 as a PNG |
| `metal-video` | Also encode frames 963–980 at 12 fps |

The label workflow uses the latest macOS PR run for the exact head.
Wait for Build to finish before requesting a preview. If the artifact
expired, rerun the build. The bot reports the build, digest and timings,
folds older reports of the same kind and removes the request label.
A newer label request can replace a pending label request. Checks remain optional.

## Trust and coverage

The Podman runner uses its job token to fetch immutable artifacts by ID.
The Mac checks the PR, owner, branch, workflow, run and current SHA using
public GitHub API metadata independently of the runner. Public API rate
limits can make a check unavailable. The Mac verifies sizes, SHA-256
digests and executable signatures. Ad hoc signatures verify integrity
and do not authenticate the contributor. Only trusted owner PRs qualify.

A logged-in macOS LaunchAgent initiates the pipe. The container has no
host mounts, Podman socket or SSH access. GPU checks use fresh temporary directories. The GPU probes run under gpu.sb. The CLI also uses preview.sb
for the private image, shaders and qualification subprocesses. Treat the
Mac as trusted CI infrastructure. Do not enable untrusted fork jobs.
The runner uses installed copies of the scripts, independent of PR contents.
Deploy reviewed changes to the helper and image together when idle.

## Capture requirements

Install Xcode, the command line tools and Homebrew ffmpeg on Apple silicon.
Keep the game at `~/awbench/input.ffpfsc` and its shader library at
`~/awbench/shaders`. Only the label workflow downloads the matching
`ps5-cli-macos-arm64.zip`. The worker modifies the temporary sampling
profile only. Neutral offscreen capture uses the CLI's native ARM64 runtime.
No precompiled title-specific runtime or training data is loaded. The public
build includes the source SMEM collector and pinned Vorbis decoder. Output
is silent. A longer clip needs a shader unavailable in the current library at
frame 981.

The CLI performs correctness qualification for these sampling requests
and omits synthetic throughput measurements. Captures stay in
`~/ps5-metal-ci/captures/<request-id>/` on the Mac. Only timing and the
relative location appear in the public PR.

## Native build prerequisites

Use Xcode 26.5, Rosetta, Homebrew CMake, Ninja and zstd. Prepare
`/private/tmp/ps5-m1-ci` (mode 0700, owned by the runner account).
Stage the same fixture-tools directory, build/deps/unicorn wheel contents,
build/deps/unicorn-2.1.4.tar.gz and stb_vorbis.c as in macos.yml, with
stb_vorbis.c at the workspace root. Prewarm the pinned FEX and checked
Unicorn prefixes using the Release configuration in build.sh on this
toolchain. Refresh the prefixes after recipe or SDK changes. The sandbox
has no network access during compilation. Missing dependencies fail the
job. Check build.log in the workspace for diagnostics.

The worker synchronizes sources by checksum and reuses Ninja build state.
Keep the workspace private and dedicated to this repository. Reprovision
it if macOS clears temporary storage. Only the packaged outputs go back
to Podman. The private preview inputs are outside the build sandbox.

## Installation

Start a rootless Podman machine. Copy this directory to
`~/ps5-metal-ci/runner` with a private parent directory (mode 0700).
Run the following from that directory under the logged-in Mac account.

```sh
python3 -B -m unittest discover
podman build -t localhost/ps5-metal .
podman run -d --name ps5-metal --restart=unless-stopped --cap-drop=all \
  --security-opt=no-new-privileges --pids-limit=256 --memory=1g --cpus=1 localhost/ps5-metal
gh api -X POST repos/coma8765/gta5-port-macos/actions/runners/registration-token --jq .token |
  podman exec -i ps5-metal bash /opt/metal/register.sh
/usr/bin/python3 install-agent.py
```

Create the three labels above. Inspect `~/ps5-metal-ci/agent.log` and
`errors.log` for failures. Start the Podman machine after reboot.

</details>
