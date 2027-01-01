# Scoped callback diagnostics

Set `PS5_CALLBACK_TIMING=1` for one scoped launch. The session writes one
`CALLBACK_PROFILE` header and eleven `CALLBACK_TOTAL` rows per observed phase
to stderr on exit, including exceptional exit. No event stream is required.
Keep the launch log private. The rows contain no guest identities.

Startup runs through retirement of the first submission. Subsequent events
go to steady state. A missing phase means it was not observed. A row with
zero requests means no new requests at that hook during that phase. Counts
belong to this pass only. A checkpoint restore does not reconstruct callback
history. Pre-existing frames can produce unmatched returns. Discard a pass
with nonzero `lost` (slot or nesting capacity exceeded).

| Family | Count one request at |
| --- | --- |
| qsort | Primary sort import, including trivial and verified native sorts |
| bsearch | Extended libc search import, including empty searches |
| once | First attempt on the flag, excluding replays after a park |
| initialize | Startup constructor list, CRT initializer, or plugin load/start |
| finalize | C++ finalizer walk or plugin stop/unload |
| thread_entry | Worker creation, including the pad launcher, tracked on the child slot |
| thread_exit | Exit destructor walk, including empty walks |
| json | Legacy initialization or live resource release through ScopedJsonInit |
| growth | Context record operation eligible for AGC buffer growth |
| notification | NP or NetCtl poll, including empty polls |
| allocator | Other installed libc replacement bridges |

A plugin rollback stays with its original load. Direct guest calls outside
these bridges are outside the measurement. `standard_limit` counts guest sorts
under the standard policy after the narrow native check declined.
`unverified_key` counts guest sorts on the expanded path without an admitted
key. `fallback_provider` counts growth requests via a checked fallback provider.

For each family and phase, check
`requests + carried = native + completed + cancelled + pending`.
Here `native` means synchronous completion, including synchronous status
returns. Failed starts and cancelled outstanding requests are cancelled.
A fault or stop without a checked return can leave work pending.
`carried` is the preceding phase's outstanding request count.

* `prepared` counts installed guest continuations. The first engine interval
  on that slot increments `invocations`, and the first such interval for the
  request increments `guest_requests`. This measures dispatch into the guest
  path, without claiming a particular instruction retired. More budget slices
  and nested service calls do not count as new invocations.
* `returns` counts accepted continuations, including intermediate replies.
  An explicit thread exit completes its entry without a RET. Rejected or
  orphaned resumes increment `unmatched`. `nested` counts requests begun on
  a slot with an outstanding callback. `parks` and `retries` track once contention.
* Divide `entry_cpu_ns` by `entries` and `resume_cpu_ns` by `resumes` for
  host thread CPU per measured attempt. These scopes cover provider work,
  excluding the common dispatcher tail. Worker entry finishes at the exit
  hook without a separately timed resume. The scopes overlap existing
  `PS5_SERVICE_TIMING` records. Never add the two reports together.
* `engine_wall_ns` covers `slices` on the innermost dispatched frame only.
  It includes backend and worker synchronization costs. `handoffs` uses
  differences in the native worker counter across those intervals.
  Guest-only CPU and blocked time are unavailable. Treat `na` and ratios
  with a zero denominator as unmeasured.

For generated checks run `ctest --test-dir build -R 'services.calibration|runtime.callback_profile'`.
For overhead comparisons take the exclusive benchmark lease and alternate
the same Release binary off/on/on/off. Generate workloads with
`build/scoped_validation_fixture DIR ITERATIONS sort-effects` or
`sort-native` and launch with `build/ps5_live DIR --execute-scoped`.
Both stop intentionally at the generated missing import. Compare terminal
state, then rank host CPU totals and engine wall totals separately.

## Static qsort proof experiment

Set `PS5_EXPERIMENT_CALLBACK_PROOFS=1` to allow an admitted static owner
to supply the unsigned key width for one expanded sort. This is off by
default and independent of timing. The runtime still reads the live text,
checks its extent and scratch space and commits through the checked sort.
A miss keeps the runtime proof and guest continuation. A linked entry alone
never authorizes a direct call.

With timing enabled, count each completed verification once in
`proof_metadata` (no decode), `proof_runtime` (decoded key) or
`proof_guest` (no usable key). Trivial sorts, the narrow four-byte service,
standard policy and failed entry checks do not run this verification.
Each non-hit has one reason. `invalid_state` means the live checks precluded
a proof, including insufficient record width for a proven key. Otherwise
`decodes` counts runtime attempts, partitioned into `metadata_off`,
`no_owner`, `stale`, `wrong_image`, `absent`, `wrong_abi` and `unsupported`
(a typed target without a key). A runtime attempt can still decline.
`verify_wall_ns` is elapsed verification time inside the entry, including
live guards and lookup. Compare it separately from `entry_cpu_ns`, which
also covers snapshot, sorting and commit for synchronous entries.

## Side-effecting compiled comparisons

The [dispatch regression](https://github.com/coma8765/gta5-port-macos/issues/1617)
uses one signed static worker. Generate three applications with the same RX
image and different writable selectors. Each sort resets four keys and checks
the sorted values, the count and all five ordered pairs written by the guest.
Only the first of two equivalent comparator bodies has a discovery edge.
`sort-hit` calls it every time, `sort-miss` calls the checked body and
`sort-mixed` alternates at the same call site. Use an even iteration count.

```sh
# Release static build, with the environment from README.md
for mode in sort-hit sort-mixed sort-miss; do
    game="$DIR/$mode"
    "$BUILD/scoped_validation_fixture" "$game" 12000 "$mode"
    python3 -B tools/arm_prebuild.py --build-dir "$BUILD" --source "$game" > "$game.worker"
done
```

With the host benchmark lease held, run each prepared worker with
`PS5_EXPERIMENT_ARM_STATIC=1` and the arguments below. Expect exit 1 at
the generated unresolved import. Keep validation output local.

```sh
"$(cat "$game.worker")" "$game" --execute-session --native-arm64 --large-mappings --validate-runtime
```

Set `PS5_FEX_TIMING`, `PS5_CALLBACK_TIMING` and
`PS5_EXPERIMENT_SCOPED_CPU_TIMING` to 1 for a separate diagnostic pass.
Check admission and `CALLBACK_TOTAL` for one guest request, five invocations,
five returns and zero synchronous sorts per operation. Compare
`ARM_CHECKED_SUMMARY` to the miss run. Each compiled comparison adds one
productive entry and 13 native charges. Check equal total work by summing
`native_instructions` and `fallback_instructions` in `FEX_STATS`.
For elapsed time set the three switches to 0, reverse the distribution order
on alternate passes and divide process wall time by completed sorts.

On master `9f7cb397`, the generated owner test starts immediately after
the checked CALL. [Dispatcher::run](../../src/cpu/arm_native.cpp) makes one
outer probe and passes the resolved block straight to `execute_resolved`.
The dynamic miss after RET is for the uncompiled continuation. A second
selection at service entry would still need to validate the live target
when scheduled. There was no duplicate comparator entry dispatch to remove.
The [trampoline](https://github.com/coma8765/gta5-port-macos/issues/1583)
and [general indirect lookup](https://github.com/coma8765/gta5-port-macos/issues/1575)
remain separate work. Recheck these counts when either path changes.

## Static bsearch experiment

Set `PS5_EXPERIMENT_BSEARCH=1` to try synchronous searches before the
first worker starts. This is off by default and independent of qsort.
Only the admitted, spill-free ascending unsigned 32-bit leaf is eligible.
The live checks cover R8, the trampoline, stack and both operand ranges.
Other comparators and unsupported mappings use scheduled guest calls.

Generate `search-proof` and `search-effects` with the same iteration count
and prepare signed static workers as in the
[benchmark guide](../../docs/benchmarking/README.md#time-the-prepared-worker).
Each iteration issues five nonempty searches. With callback timing enabled,
expect five native completions and zero invocations per eligible iteration
or eleven guest invocations and returns on the checked path. Empty requests
also count as native, so exclude them when counting proof hits. Compare
complete scoped execution with callback timing disabled under the exclusive
host lease, alternating the same prepared inputs.
