# Diagnosing scoped runtime failures

> **Archived instructions**
> See [Runtime validation and checkpoints](../testing/RUNTIME.md) for the
> Automatic launch command and a generated failure. The checkpoint flags
> and failure search below describe an older interface.

Use `--validate-runtime` with `--execute-scoped` to see which guest operation
failed, what arguments it supplied, and what happened immediately beforehand.
It runs the same providers and preserves their return values and stop rules.
It requires no game-specific symbols or external services.

## Capture a failure

Use the normal Release build and a private output directory. The report contains
guest addresses and register values that may include sensitive data. Keep the
log and any checkpoint outside the repository.

```sh
umask 077
build/ps5_live "$GAME" --execute-scoped --validate-runtime \
    --checkpoint-load "$PRIVATE/startup.ps5state" \
    2>"$PRIVATE/validation.log"
```

Omit `--checkpoint-load` for a cold launch. The usual runtime result stays on
stdout. An unsuccessful scoped execution emits one JSON line on stderr alongside
existing qualification and checkpoint messages. Extract the key fields with

```sh
grep '^{"type":"runtime_validation"' "$PRIVATE/validation.log" |
    jq '{category,reason,event,current,last_provider_error,recent:.history[-5:]}'
```

For example, if a guest tries to create a thread with a null output pointer,
the provider can return an error without stopping the guest. If the guest
subsequently calls an unresolved import, `current` identifies that import.
`last_provider_error` can still show `scePthreadCreate`, its numeric result,
and `null_thread_output` even if more than 256 calls intervened. A previous
error is context, not proof of causation. Busy locks and timeouts can be normal.

## Read the evidence

* `version` is 1. `reason` matches the ordinary scoped stop reason. `category`
  groups the evidence. `unresolved_import` indicates a deferred binding.
  `unsupported_service` indicates a service or virtual call the dispatcher
  cannot handle. Neither establishes a guest programming error.
* `invalid_guest_argument` identifies selected provider checks. `memory_access`,
  `guest_control_flow`, `synchronization`, `cpu_instruction`, `gpu` and
  `unsupported_gpu` help locate other failures. Inspect the original reason
  when the cause is `inconclusive`. A blocked scheduler alone cannot prove a
  deadlock. The validator does not build a wait graph or emulate missing calls.
* `event` counts dispatch boundaries, including retries and callback returns.
  `service_count` follows the runtime's completed-call counter. The top level
  includes the selected thread, guest and trap PCs, and fault address where
  available. A GPU decoder exception may add `gpu` with offset, address, size
  in bytes, operation and stage.
* `current` is the failing imported service or null for a failure outside
  import dispatch. `history` holds up to 256 earlier attempts in chronological
  order across guest threads. `no_direct_return` covers parked calls, guest
  callbacks and thread exits. These have no made-up result. A retry is a
  separate attempt. Internal scheduler events are excluded from the ring.
* When a worker is selected, `worker_history` holds its last 32 dispatches
  including the current exit. `worker_evicted` counts older dispatches dropped
  for that worker. Each row samples global `service_count` and the worker's
  completed services (`worker_services`) before dispatch. Subtract the change
  in worker completions from the change in global completions to count other
  threads' completed services between rows. Reusing a thread slot starts a new
  history. A restored pass has no observations from before the checkpoint.
* `sleep_park` records a suspended microsecond request. `sleep_resume` marks
  dispatch of the saved import when it returns, not the exact timer expiry.
  `sleep_immediate` records a zero request. Compare `ticks` from successive
  `read_tsc` or successive `process_counter` returns with `sleep_us` using
  the corresponding counter frequency. Missing samples and unavailable
  return PCs are null. Zero is a valid sample or fault address.
* `sleep_progress` joins sleeping workers to `worker_lifecycle` by generation.
  Each live generation keeps its first 128 sleep attempts (64 ordinary
  park/resume pairs) and latest 16 beyond that prefix. Compare matching
  ordinals across outcomes. `omitted` counts missing middle attempts.
  The first eight and last eight retired sleeping generations survive slot
  reuse. With 65 live slots the total is at most 11,664 samples.
  `retired_dropped` counts discarded generations. A pass starts empty,
  including on restore (`restored`). Event, global service and synchronous
  APR submission totals can start at checkpoint values. APR completions
  include submissions with command errors, independent of individual reads.
* Dispatches, budget exits, worker completions and non-busy semaphore
  transitions count from pass start. Dispatch counters include the current
  exit and survive flip resets. Service counts precede completion.
  `completed` records whether this attempt reached service completion.
  `next_fresh` captures the next fresh service or fault exit after completion
  before classifying its import, or null if absent. A saved retry supplies
  no new register relationships. Native charges and checked retirements
  are null because the engine does not expose these totals.
  Unchanged counters show no observed progress in those operations.
  Neither unchanged nor advancing totals identify a producer or prove a cause.
* In the generated timeout example, two TSC samples bracket a sleep. The
  guest checks for one millisecond of elapsed ticks before reading address
  zero. The fault PC identifies that read in the known fixture. In general,
  exit PCs and saved return addresses do not reveal intermediate branches,
  shared values, countdowns or the cause of a fault.
* Calls include the NID, requested module (up to 64 bytes), optional known
  service name, thread, guest PC, trap PC, validated stack return address when
  readable, and the six raw integer argument registers in SysV order
  (RDI, RSI, RDX, RCX, R8, R9). Unused registers may contain unrelated values.
  `result` is the raw integer return or null. Use a lossless integer parser
  for 64-bit values. No memory payloads, host pointers or stack dumps are read
  by the recorder.
* Only worker create/join, scoped POSIX synchronization and direct/batch
  mapping providers have their nonzero returns marked as `provider_error`.
  Pointer and handle results are not interpreted as errors. Findings are
  computed when reporting, using saved register values for selected thread,
  memory-copy and mapping contracts. Existing provider and CPU guards continue
  to check live memory, handles and permissions.

## Checkpoint workflow

To save a boundary just before a discovered failure, add these options to the
first command, using a new destination.

```sh
--checkpoint-before-failure --checkpoint-save "$PRIVATE/before.ps5state"
```

[Failure search](scoped-checkpoints.md) runs a second pass to reconstruct the
boundary. The failing pass reports its history. The successful save emits no
validation report. Reload the new file with or without validation. History is
local to one pass and starts empty after restore. The flag does not change
checkpoint identity or serialize any diagnostic data. Qualification errors and
CLI usage errors happen before scoped execution and retain their usual output.

## Measure local overhead

With validation disabled there is no history allocation. When enabled the
runtime allocates a global ring and a fixed ring per live worker and
formats JSON only on failure. Timing-sensitive guests may still schedule
differently. To measure the local cost with generated guests, run

```sh
cmake --build build --target ps5_live scoped_validation_fixture --parallel
python3 tests/runtime/measure_scoped_validation.py build --calls 500000 --pairs 10
```

Each pair alternates which mode runs first. Both modes must reach the same
failure with the same ordinary result. Subtracting the short run from the long
one reduces the effect of launch, qualification and report formatting. The
result is an estimate for repeated lightweight calls on this machine. It
does not predict a particular game's service mix.
