# Physical Metal runner

The macOS checks workflow builds the two GPU tests on macos-26. It uploads
`metal-<PR head SHA>` from the same Release tree as the CLI and GUI. Like
the other checks, the checkout includes GitHub's simulated merge with master.
The physical job needs a successful Build. It can run alongside CPU tests
and the benchmark. Build and GitHub queue time are separate from its five
minute timeout. No host binaries or default branch artifacts are substituted.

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
One physical job runs at a time with one pending slot. A newer request
can replace the pending one. Checks remain optional.

## Trust and coverage

The Podman runner uses its job token to fetch immutable artifacts by ID.
The Mac checks the PR, owner, branch, workflow, run and current SHA using
public GitHub API metadata independently of the runner. Public API rate
limits can make a check unavailable. The Mac verifies sizes, SHA-256
digests and executable signatures. Ad hoc signatures verify integrity
and do not authenticate the contributor. Only trusted owner PRs qualify.

A logged-in macOS LaunchAgent initiates the pipe. The container has no
host mounts, Podman socket or SSH access. Each request uses a new temporary
directory. The GPU probes run under gpu.sb. The CLI also uses preview.sb
for the private image, shaders and qualification subprocesses. Treat the
Mac as trusted CI infrastructure. Do not enable untrusted fork jobs.
The runner uses installed copies of the scripts, independent of PR contents.
Deploy reviewed changes to the helper and image together when idle.

## Capture requirements

Install Xcode, the command line tools and Homebrew ffmpeg on Apple silicon.
Keep the game at `~/awbench/input.ffpfsc` and its shader library at
`~/awbench/shaders`. Only the label workflow downloads the matching
`ps5-cli-macos-arm64.zip`. The worker modifies the temporary sampling
profile only. Neutral offscreen capture uses the CLI's Unicorn backend
with native ARM64 block acceleration. No precompiled title-specific runtime
or training data is loaded. The public build includes the source SMEM
collector and pinned Vorbis decoder. Output is silent. A longer clip
needs a shader unavailable in the current library at frame 981.

The CLI performs correctness qualification for these sampling requests
and omits synthetic throughput measurements. Captures stay in
`~/ps5-metal-ci/captures/<request-id>/` on the Mac. Only timing and the
relative location appear in the public PR.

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
