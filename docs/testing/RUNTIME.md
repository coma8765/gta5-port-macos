# Runtime validation and checkpoints

Use a generated guest to reproduce a stop and check whether restoring
state leads to the same result. The examples use **Automatic** with a
[static Release build](../../README.md#build-and-test). Run them from the
repository root in the build's Python environment. No game files are needed.

## Run the regression checks

```sh
python3 -B tools/test_arm_replay.py
cmake --build build --parallel 4 --target \
  ps5_live ps5run ps5_native_text scoped_validation_fixture gpu_replay \
  scoped_validation_test scoped_validation_class_test
ctest --test-dir build --parallel 1 --no-tests=error --output-on-failure \
  -R '^runtime[.](scoped_validation|scoped_validation_class|native_checkpoint_graphics)$'
```

Expect three CTests. The first two check the recorder and its failure
categories. [The graphics regression](../../tests/runtime/native_checkpoint.py)
compares a fresh run, a run that saves and continues, and a restored run.
It also rejects damaged and incompatible archives. The Python tests use
synthetic records and can run without a native build.

## Reproduce a stop

The [preparation helper](../../tools/arm_prebuild.py) links or reuses a
signed worker for the selected image. The generic `build/ps5_live` in a
static build has no program for this guest. Use the helper for both runs.

This example saves after one submission retires. The guest deliberately
calls an unresolved import after its second retirement. Both launches
should return **exit code 1** with that same stop. The temporary directory
and checkpoint are discarded when the example finishes.

```sh
python3 -B - <<'PY'
import json, subprocess, sys, tempfile
from pathlib import Path

with tempfile.TemporaryDirectory() as folder:
    guest, state = Path(folder) / "graphics", Path(folder) / "state"
    subprocess.run(["build/scoped_validation_fixture", guest, "2", "graphics"], check=True)
    launch = [sys.executable, "-B", "tools/arm_prebuild.py", "--build-dir", "build",
              "--source", guest, "--launch", "--auto", "--validate-runtime",
              "--native-checkpoint"]
    for action, trigger in [("save", ["--checkpoint-after-submission", "1"]), ("load", [])]:
        run = subprocess.run([*launch, "--checkpoint-" + action, state, *trigger],
                             capture_output=True, text=True)
        if (run.returncode != 1 or "checkpoint_arm_admitted=1" not in run.stderr
                or f"checkpoint_{action}_ms=" not in run.stderr):
            raise SystemExit(f"Check the {action} step and worker admission")
        result = json.loads(run.stdout)
        report, = [json.loads(line) for line in run.stderr.splitlines()
                   if line.startswith('{"type":"runtime_validation"')]
        print(action, result["reason"], report["category"], result["nid"],
              result["retired_submissions"], result["service_count"])
PY
```

Both rows should show `unresolved_call`, category `unresolved_import`, NID
`BBBBBBBBBBB`, two retired submissions and the same completed service count.
The saved run's final failure describes the later import. The
`checkpoint_save_ms` and `checkpoint_load_ms` records on stderr confirm the
transfers and include the call and event counts at the saved boundary.
Retirement alone gives no evidence of a displayed frame.

## Read a validation report

`--validate-runtime` keeps the ordinary result on stdout. On a runtime
failure, look for the [`runtime_validation` JSON record](../../experiments/live/scoped_validation.hpp)
among the diagnostics on stderr. Argument and qualification errors can
stop earlier. Start with the original `reason` and its
[category](../../experiments/live/scoped_validation_class.hpp).

| Field | Interpretation |
| --- | --- |
| `event` and `service_count` | Dispatch boundaries include retries and callback returns. The service count tracks completed calls. |
| `current` and `history` | The failing import, when present, and up to 256 earlier attempts in chronological order. After restore, history starts empty. Compare the suffix after the saved event. |
| `last_provider_error` | A previous provider error that may have been handled. Check how the guest responded before attributing the stop to it. |
| `worker_history` and `worker_lifecycle` | Inspect the selected worker's last 32 dispatches when available. Use generation IDs to distinguish reused thread slots. |

## Choose a checkpoint boundary

Use `--auto --native-checkpoint` with `--checkpoint-save NEW_FILE` and
exactly one [trigger](../../experiments/live/scoped_live.hpp).

- `--checkpoint-after-init` saves after the initializer boundary. More
  startup work can follow.
- `--checkpoint-after-calls N` saves at the completed service count.
- `--checkpoint-after-submission N` saves after a synchronous retirement.
  Counts are positive and absolute, including work before a restore.

A normal save continues execution. The [reference replay tool](../architecture/STATIC_REFERENCE.md)
uses `--stop-after-checkpoint` for a separate, fresh headless observation.
For a restore, use `--checkpoint-load FILE` with the same source, matching
worker, timeout and unscaled guest clock. Keep the Automatic mapping
defaults. Omit `--stop-after-first-submission` because it stops before
retirement and cannot be combined with a save or load. A window accepts
a load only. Keep saves, observations and GPU captures headless.
Older reference-engine archives are incompatible.

The [runtime](../../experiments/live/scoped_live.cpp) checks the fresh
image before restoring state. If it reports `checkpoint_pending_compute`
or `checkpoint_pending_qsort`, choose a boundary after the operation
finishes. A checkpoint can contain guest memory. Keep archives and raw
diagnostics outside Git and follow the [reporting guidance](../SECURITY.md).

### Rotate checkpoints during a headless run

Choose a new directory under a private parent outside the source tree.
For example, to retain at most three archives and 8 GiB in total, run

```sh
python3 -B tools/arm_prebuild.py --build-dir build --source "$SOURCE" --launch \
  --auto --native-checkpoint --checkpoint-dir "$PRIVATE/run-1" \
  --checkpoint-every-calls 100000 --checkpoint-keep 3 --checkpoint-keep-bytes 8589934592
```

Supply all four rotation options together. The interval is 4 through
1,000,000,000 completed service calls, the count is 1 through 64 and the
byte budget is 64 through 343,597,383,680 bytes. The individual archive
limit still applies. A short interval can spend most of the session
writing archives. Pauses count against the host deadline.

The runtime creates the directory exclusively (0700) after native admission
and any successful restore. Each file is named `CALLS.ps5state` (0600).
To resume, add `--checkpoint-load "$PRIVATE/run-1/200000.ps5state"` for
an actual saved file and change the destination to `"$PRIVATE/run-2"`.
The first trigger is the next absolute multiple strictly above the loaded
count. Omit all four rotation options for a normal load. Exact worker
matching remains the default. Rotation cannot accompany one-shot triggers,
observations, menu probes, capture, submission stepping or a window.

At each trigger the dispatcher checks for pending work, including guest
callbacks and GPU reservations. A busy boundary gets one retry halfway
to the next trigger (rounded down). A write failure waits until the next
interval. Two consecutive failures, an oversized archive, a pruning error
or dynamic modules disable further saves. Cancellation and deadline errors
still stop the session. Each `checkpoint_rotation` line reports the outcome,
absolute calls, reason, retained count and bytes, next attempt (zero when
disabled) and pause in microseconds.

Allow temporary space for one more archive. The writer syncs a private
temporary file and publishes without replacing an existing name. Only
then does it prune the oldest files created by this run until both limits
hold. Keep the directory untouched during execution. A hard kill can
leave a temporary suffix or an extra complete file, as can a cleanup
failure. No subsequent run scans or cleans old directories. Use only
final names and the normal validated loader.

#### Generated rotation comparison

Build `rolling_checkpoint_test` alongside the [Release targets](../../README.md#build-and-test).
Repeat the [generated worker test](../../tests/runtime/native_checkpoint_rolling.py)
three times with `ctest --test-dir build -V --repeat until-fail:3 -R '^runtime[.]native_checkpoint_rolling$'`.
Run `runtime.rolling_checkpoint` separately for injected failures and queue deferral.

On the #2414 implementation based on `2f5b1737` (Apple silicon, static Release,
Clang 21), three serial runs of `graphics-split` gave these medians from
signed worker launch through the same unresolved import at call 17, after
two retired submissions. Each run warmed qualification first and excluded
worker generation. Host load varied, so the wall times cannot establish
a speedup.

| Mode | Wall ms | Calls skipped | Saves | Retained output bytes |
| --- | ---: | ---: | ---: | ---: |
| Ordinary | 1,224 | 0 | 0 | 0 |
| Every four calls, keep two | 1,308 | 0 | 4 | 545,263 |
| Restore call 12, rotation off | 1,212 | 12 | 0 | 0 |
| Restore call 12, keep one | 1,187 | 12 | 1 | 272,730 |

All four attempts succeeded without deferral. Median pauses at calls
4, 8, 12 and 16 were 11.47, 6.61, 6.49 and 11.63 ms. Loading took 10 ms.
With a count of eight and 273,754 bytes available for retention, only
call 16 remained. The separate `once-targets` guest deferred at call 5
(`checkpoint_pending_once`) and saved at 7. These fixtures establish
continuation and rotation behavior only. Game timings and menu progress
remain unverified.

### Reuse a checkpoint across a display label rebuild

The default identity still includes the running Mach-O UUID. Use the original
worker for existing archives. The only supported rebuild in version 1 changes
the Metal presentation command buffer label between `Scanout` and `Present`.
This is a diagnostic label in [the presenter](../../experiments/live/window.mm).
It never selects a shader, changes a draw or enters serialized state.

Use an isolated static build without an external `optimized/index.json`
beside the build directory. Set `SOURCE` to the generated guest directory
and `STATE` to a new file in a private directory. Keep the environment,
build and source fixed. Both operations must opt in.

```sh
python3 -B tools/arm_prebuild.py --build-dir build --source "${SOURCE:?}" \
  --display-label Scanout --launch --auto --native-checkpoint \
  --checkpoint-renderer-compatible --checkpoint-save "${STATE:?}" \
  --checkpoint-after-submission 1
python3 -B tools/arm_prebuild.py --build-dir build --source "${SOURCE:?}" \
  --display-label Present --launch --auto --native-checkpoint \
  --checkpoint-renderer-compatible --checkpoint-load "${STATE:?}"
```

[Worker preparation](../../tools/arm_prebuild.py) adds content hashes for
the compiler, linker driver, objects and archives to the existing recipe,
generator, extractor and guest input fingerprint. The signed `PS5R0001`
record contains that common key, the label and a digest of the ordered
generated objects. Each label has its own cache key and signed worker.
Normal qualification and ARM admission still apply.

[The verifier](../../experiments/live/renderer_identity.cpp) checks the
private cache key and exact manifest digest, strict signature, hardened
runtime and JIT entitlement. It hashes the linked file up to the verified
trailing signature, excluding only the UUID and seven label bytes. This
retains the build and program digests, code, data and layout. It also
binds the sorted `PS5_` environment. The usual module snapshots, provider
bindings, execution and service ABI, heap and mapping choices, graphics
contracts, clock and timeout still enter the archive identity. The
[archive reader](../../src/checkpoint/archive.hpp) compares it before
calling the state visitor.

Version 1 supports headless Automatic only. It excludes replay saves,
external shader indexes and indexed compiler overrides. A changed build
path, instrumentation setting or regenerated object can cause rejection.
On `checkpoint_renderer_proof` or `checkpoint_incompatible`, start fresh
without the checkpoint flags. Never edit an archive or reuse a proof
from another worker.

Run `ctest --test-dir build -V -R '^runtime[.]native_checkpoint_renderer$'`
for the [generated comparison](../../tests/runtime/native_checkpoint_renderer.py).
After the first submission the guest clears a label, submits again, joins
a worker and software-renders four RGBA pixels in direct memory. Compare
both rows, the remaining service history and terminal guest state with
the destination worker's uninterrupted run. This test does not present
a window or validate a game's Metal output.

### Run a headless menu probe after restore

Read `flips=N` from the save record. Choose three **absolute** VideoOut
milestones with `N < A < B < C`. Blank flips occupy sequence numbers but
cannot supply an image. Use a fresh private output directory for each run.
For example, with a default-timeout archive saved at flip 5, run from the
repository root with `SOURCE`, `STATE` and `PRIVATE` set locally.

```sh
frames=$(mktemp -d "${PRIVATE:?}/probe.XXXXXX") || exit 1
PS5_SCOPED_READBACK_DIR="$frames" PS5_SCOPED_READBACK_CHANGES=0 \
  python3 -B tools/arm_prebuild.py --build-dir build --source "${SOURCE:?}" \
  --launch --auto --native-checkpoint --checkpoint-load "${STATE:?}" \
  --menu-probe-flips 6,7,8
```

Keep the same verified worker and timeout. A passed first target fails with
`menu_probe_target_passed` before the guest steps. The probe cannot run in a
window or alongside a save, observation, submission step, draw skip or GPU
capture. The script lives only in the new host session.

Input starts neutral. After publishing A, the next two successful connected
`scePadRead` or `scePadReadState` samples deliver Down and its release.
B arms Cross and its release. Failed reads consume neither. Allow enough
flips for both samples before each following target. Missing a required
surface or release fails the probe.

To acknowledge a prompt and test reversible movement in one session, use
an explicit list on either a fresh launch or a verified restore. For example,
to capture before Cross, after Cross, after Down and after Up, replace the
last line above with these arguments.

```sh
  --menu-probe-flips 10,40,60,80 --menu-probe-buttons cross,down,up
```

Choose one to eight comma-separated names from `up`, `right`, `down`, `left`,
`circle` and `cross`. Repeated names generate separate taps. Supply one more
strictly increasing positive flip number than buttons. Each successful
capture arms the next tap except the final capture, which records the
result after release. Choose gaps that allow the guest to read both samples
and redraw. Check for six events and four images in this example. Verify
that the menu appears, the selection moves and the selection returns.

Compare an uninterrupted launch (omit the checkpoint flags) at the same
targets. Check `menu_restored_flips`, `menu_fresh_surfaces` and
`menu_captures` separately from the two `menu_events` per tap. Compare the
new `flip-N.ppm` files and their JSON sidecars. Existing files cannot be
overwritten. Even `menu_probe_complete` requires independent image review
to establish a menu response.

The [native iteration test](../../tests/runtime/native_checkpoint_iteration.py)
uses a release-only guest to check the verified restore, skipped prefix and
absence of fresh frames. The [video test](../../tests/runtime/scoped_video.cpp)
compares input-dependent pixels and events across a generated VideoOut and
pad archive at flip 5. Run both with the parser and input controls.

```sh
cmake --build build --parallel 4 --target ps5_live ps5run ps5_native_text \
  scoped_validation_fixture scoped_entry_test scoped_video_test pad_test
ctest --test-dir build --no-tests=error --output-on-failure \
  -R '^(runtime[.](native_checkpoint_menu|scoped_entry|scoped_video)|services[.]pad)$'
```

### Diagnose a native allocation refusal

For `checkpoint_native_allocation`, stderr reports a fixed `cause` without
guest addresses or contents. The generated `graphics-split` guest protects
the second 16 KiB page of a writable data segment before submission 1.
The native archive marks adjacent fragments of the same allocation and
restores them together before replaying read-only protections. The loader
must provide the original whole writable segment or leave the range free.

- `missing` and `partial` indicate incomplete coverage or a checked range
  crossing allocations. `extent` indicates backing left by a partial unmap.
- `grants` means checked and native permissions disagree. `split_grants`
  excludes splits other than aligned writable data with read-only subranges.
  Unicorn boundaries and permissions must also match exactly.
- `alias` excludes shared device views. `retained`, `gpu_fence` and
  `read_watch` require the owner to release the memory user, retire GPU
  work or end observation before another attempt. Saving does none of these.

## Trace a failed call or wait

Match `current` to the [import identity and service contract](IMPORTS.md).
The six integer argument slots follow the x86-64 System V order
`RDI, RSI, RDX, RCX, R8, R9`. Interpret only the registers used by the
signature. A null result can mean the call parked, entered a callback or
exited a thread. A retry has its own event. Keep 64-bit values intact.

For a blocked worker, compare its generation, dispatches, completed services
and budget exits. Check the producer that should signal the wait. A
`sleep_resume` records dispatch of a saved call and can occur after the
timer expired. Evicted history or an unchanged counter cannot establish a
deadlock. Choose a diagnostic for the specific gap.

- **File reads.** With `PS5_VERIFY_ARCHIVE_READ=1`, the
  [readback check](../../src/services/archive_probe.hpp) compares copied
  bytes with guest memory. `PS5_VERIFY_ARCHIVE_SUFFIX` optionally filters
  paths by a case-sensitive suffix. `ARCHIVE_READ_VERIFIED` reports the
  first successful match per host thread. It excludes loader reads and EOF
  padding. Check request completion and subsequent guest use separately.
- **Service costs.** `PS5_SERVICE_TIMING=1` emits [`SERVICE_NS`](../../experiments/live/service_timer.hpp)
  records on stderr. Analyze one private log with
  `python3 -B tools/service_trace.py "$LOG"`. The [reducer](../../tools/service_trace.py)
  separates startup and the incomplete tail from complete flip intervals.
  It flags totals of at least 5 ms of estimated thread CPU time. Nested
  and deferred work limit attribution. Keep timing off for normal runs.

## Check a change across applications

Use the [generated worker test](../../tests/runtime/static_worker.py) for
selection, rejection and a repeated service trace. Add a small generated
guest for the first unsupported operation. For a threading change, have a
worker write a value, signal the parent and exit. Verify the observed value
and join result. Repeat with cancellation during the wait and check that
the next session starts cleanly.

When a service gains mutable state, compare fresh execution, save-and-continue
and restore. Check the final reason, call identity, service counts, worker
lifecycle and retired submissions. Compare the history after the saved event.
Reject unsupported boundaries explicitly. For example, dynamic module use
can produce `checkpoint_dynamic_modules`.

### Proposed two-game qualification

These are acceptance targets for authorized local testing. Generated
checks alone leave them unverified. Use the same build, **Automatic**
settings and input protocol. Record each game's results separately.

| Exercise | What to verify |
| --- | --- |
| Cold starts | For each game, run three launches with fresh workers and independent empty cache roots. Require 60 seconds of visible, controlled play per launch. |
| Same UI host | Start A → B → A with fresh workers, first with independent empty caches, then with a shared cache populated by both games. Check miss and hit counters. Repeat after restarting the host to separate the two cases. |
| Interrupted launches | Repeat A → B → A with B cancelled, then with B failing. A must start with neutral input and isolated saves. Check for inherited handles, registrations, callbacks, pending writes and frames from the prior session. |
| Sustained play | Run each game for ten minutes with a scene transition. Compare idle and active input, frame pacing and memory growth. For streaming changes, observe movement, a completed read and a subsequent response to input. |

In each interactive run, link a real UI input to a pad poll, guest state
change, selected flip, GPU completion and [visible frame](../user_interface/README.md#session-controls)
in the same session. Report median and p95 frame times, stalls and memory
growth separately. Mark each milestone as passed, blocked or untested.
For a block, identify the last completed service and the first missing
capability. Limit compatibility claims to the scenes exercised. Keep
recordings private and scripted actions in tests.
