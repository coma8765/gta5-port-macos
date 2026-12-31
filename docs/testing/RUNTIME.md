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
