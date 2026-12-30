# Scoped guest checkpoints

> **Archived instructions**
> The reference-engine archives and stop-on-save commands below are historical. Current checkpoints require a matching static worker and `--auto --native-checkpoint`. Saving continues execution. See the [current launcher instructions](../../README.md#reproduce-the-experiments).

Use a local Release build of `ps5_live` with Unicorn 2.1.4 on Apple silicon.
Use a fresh output path outside the repository. Treat the file as private game
data. Anyone who can read it can read the guest's entire address space.

```sh
build/ps5_live "$GAME" --execute-scoped \
  --checkpoint-after-calls 89000000 --checkpoint-save "$STATE/startup.ps5state"

build/ps5_live "$GAME" --execute-scoped \
  --checkpoint-load "$STATE/startup.ps5state"

build/ps5_live "$GAME" --execute-scoped \
  --checkpoint-load "$STATE/startup.ps5state" \
  --checkpoint-before-import "$NID" --checkpoint-save "$STATE/next.ps5state"
```

A successful save stops execution with status 0 and reason `checkpoint_saved`.
Load alone continues through the ordinary dispatcher and returns its usual
status, including 1 for a runtime failure. A run that stops before a requested
trigger reports the real stop. A file that already exists is never replaced.

## Repeating an indexed submission

Use the same CPU selection, mapping profile and indexed compiler configuration
for save and load. The default checkpoint backend remains Unicorn. A checked
FEX build with no generated ARM owner can opt in with `--experimental-fexcore`.
The ordinary ARM64-first launch path is unchanged.

```sh
build/ps5_live "$GAME" --execute-session --experimental-fexcore --extended-mappings \
  --checkpoint-after-submission "$RETIRED" --checkpoint-save "$STATE/before.ps5state"
build/ps5_live "$GAME" --execute-session --experimental-fexcore --extended-mappings \
  --checkpoint-load "$STATE/before.ps5state"
```

Keep any shader library and exporter arguments on both commands. Choose a
successful retirement before the rejection. After fixing and replaying the
archived packet, load the same state to exercise the live queue again. To
advance the boundary, add a larger absolute retirement count and a fresh
save path to the load command.

Indexed compiler sessions record the graphics queue serial and the verified
raster registers. Unknown history stays unknown. The indexed archive identity
binds the exporter, validator and translator paths and excludes older sessions
lacking these fields. Archives without indexed tools
retain their previous layout. Checked FEX restores guest registers and shared
memory into a fresh engine and rebuilds host translations. The CPU version
field rejects loads across backends.

## Continuing in a window

Prefix a load-only session with `--window` to continue with keyboard input.
After the archive and worker slots validate, the window clears held keys and
queued input. Release and press any keys held during loading. New controller
samples use the ordinary live timestamps. No host events are restored.

Headless loads, saves, failure retries, checkpoint observation and GPU capture
remain independent of the window controller. Use the headless mode for a
repeatable baseline. An interactive continuation cannot be saved again.

## Native automatic checkpoints

Save headlessly in automatic mode with a qualified generated ARM64 owner
and checked FEX fallback. Pass the opt-in on both launches. The same options work with a
selection-specific worker through the normal automatic launcher.

```sh
build/ps5_live "$IMAGE" --auto --native-checkpoint \
  --checkpoint-save "$STATE/retired.ps5state" --checkpoint-after-submission 1
build/ps5_live "$IMAGE" --auto --native-checkpoint \
  --checkpoint-load "$STATE/retired.ps5state"
```

For fresh input, use the same worker and replace the second command with
`build/ps5_live --window "$IMAGE" --auto --native-checkpoint --checkpoint-load "$STATE/retired.ps5state"`.
The window accepts only a load. Keep saves, observation and GPU capture
headless. Input starts after owner admission and full archive validation,
as described above. A failed controller reset aborts the continuation.

A native save publishes once and **continues** by default. A fresh headless
save through [the replay tool](../architecture/STATIC_REFERENCE.md)
uses `--stop-after-checkpoint` with eight private input bytes on stdin.
It observes the whole prefix and exits immediately after saving. It cannot
also load state or select a later observation boundary. Check stderr for
`checkpoint_save_ms` and the absolute call and event counts. The final
status describes the actual run, including a later failure. A requested
boundary must be after initialization, a service count, or a synchronous
submission retirement. The provider has returned and the dispatcher has
yet to select the next thread. No deadline or dispatch allowance is renewed
by saving. Loading starts the usual per-launch watchdog and retains the
remaining dispatch allowance. Keep the same seconds setting and unscaled
guest clock.

Add `--gpu-capture-dir NEW_DIR` to journal GPU submissions across a native
save. The save never resets the writer or its budget. Each launch allows
512 MiB of accepted frame and range files plus the existing 16 MiB index
and one bounded rejection sidecar. On payload or submission count exhaustion,
`capture_limit` ends the recorded history. Execution continues. A later
rejection can still report its stage and reason with `missing_evidence`.
A deferred compute wait ends the synchronous recording at the preceding
boundary with `capture_limit` and reports `reason=deferred_compute` on stderr.
The queue still waits for the guest signal. No retirement is inferred.
Recording failures report `gpu_capture_incomplete=1` on stderr. An unfinished
index cannot establish replay.

Restore always requires a new journal directory when capturing. Earlier
retirements or suspensions add a checksum-covered `missing_prefix` record.
Only the suffix is inventoried. Rendering fails without emitting frames,
and a rejected attempt reports `missing_evidence` even with all local inputs.
Only offline replay with matching stage and reason establishes reproduction.

The v5 identity binds the running Mach-O UUID, modules, bindings, automatic
memory and service limits, and renderer configuration. Rebuilds can require
recapture. The owner must pass fresh admission before restore. The launcher
never selects a reference-only backend for this mode. The normal checked
instruction recovery path remains enabled. Stderr reports owner admission
and the per-process FEX reference path count, which includes Unicorn
instruction recovery. Worker hosts and translation caches are rebuilt.

Use private, regular files owned by the current user. Keep the source and
shader inputs unchanged. The existing checksum protects against accidental
damage only. The automatic 8 GiB direct allocation policy stays in effect,
with a separate native snapshot cap of 12 GiB mapped (8 GiB direct plus
4 GiB headroom), 262144 mapping records, 65 CPU contexts and 5 GiB on
disk. At most 4 GiB of mapping payload may be present. Each nonzero
64 KiB chunk counts in full, including the actual length of a short tail.
Zero markers still consume coverage and archive space. Restore borrows
payload from the verified archive and skips absent data on fresh native
backing. Existing data is cleared where needed and all code is compared.
The limits bound guest bytes, not peak RSS. Host page rounding, mapping
metadata, the verified file and restored service state also consume memory.

Fragmented allocations, merged backing
views, outstanding graphics or callback work without a representation,
archived host input, explicit mapping/CPU overrides, single-submission capture and
pre-dispatch triggers are unsupported. Retired slot counters, register
history, suspension and known indexed raster state survive. Missing raster
history remains unknown. Ordinary checkpoints below retain their original
identity, triggers and stop-on-save behavior.

### Generated iteration control

From the source directory, use a private Release build with static launch
and the generated validation fixture. Repeat on each revision.

```sh
python3 -B tests/runtime/native_checkpoint_iteration.py . "$BUILD" early
python3 -B tests/runtime/native_checkpoint_iteration.py . "$BUILD" late
```

The early run saves after six calls, the late run after retirement one.
Each warms the signed worker, saves once and alternates four pairs through
the same failed import after retirement two. Wall time includes launcher
verification and process exit. Transfer times are truncated milliseconds
within those totals. Break-even assumes a needed cold run already pays for
startup and uses the median paired saving per reuse. A null result means
no positive saving. Exclude build and checkout wait time. The tiny fixture
checks skipped dispatches and effects, not real startup performance.

## Selecting the boundary

Specify exactly one trigger with `--checkpoint-save`. Counts are positive,
absolute and include work before a restore.

| Trigger | Boundary |
| --- | --- |
| `--checkpoint-after-init` | Return from the guest libc heap initializer, or the initial environment call when there is no replacement initializer. Other guest startup work may still follow. |
| `--checkpoint-after-calls N` | Immediately after the scoped service counter reaches N, before the next scheduler selection. |
| `--checkpoint-before-import NID` | Next matching 11-character NID. The scheduler has already selected the thread. The pending INT3 event is included, and the provider has yet to run. |
| `--checkpoint-after-submission N` | After N successful synchronous retirements. A rejected submission or capture-only stop does not retire. |
| `--checkpoint-before-event N` | Before dispatch N, counting callback returns, retries and worker exits. Use the failure event printed on stderr by a prior checkpoint run. |
| `--checkpoint-before-failure` | Discover the failing event, then automatically repeat from the original input checkpoint or startup and stop one dispatch before it. |

Failure discovery can take two passes. It avoids persisting partially executed
providers. The second pass checks the preceding dispatch order using a rolling
fingerprint of thread, trap and stack pointer. This check cannot establish
that wall-clock inputs or a later failure will repeat. Prefer a known import
or call count when timing matters. Cancellation and pre-dispatch failures do
not trigger a retry. Failure discovery excludes capture-file output.

## Checking continuation

Run cold and restored with the same `--checkpoint-observe-from N` set to the
saved service count. Compare the following stderr fields and the final JSON.

* `checkpoint_observed` and `sequence_sha256` cover each subsequent dispatch
  in order, including thread, trap and resume PC. The binding table is part
  of compatibility, so each imported trap keeps the same meaning.
* `submissions` and `commands_sha256` cover queue, word count and all command
  words at each successfully decoded submission, including a submission that
  later fails to retire. Zero submissions provide no command-buffer evidence.
* Compare reason, NID, PC, return address, fault address, service and worker
  counts, queue serial progress and graphics counters.

`checkpoint_save_ms` measures encoding through publication.
`checkpoint_load_ms` includes file read, checksum, CPU and provider restore.
Both exclude the normal launcher's build qualification, module planning and
fresh loader setup. Scoped startup uses a separate correctness-only qualification receipt.
It runs the required controls, launch checks, cancellations and scheduler
seeds without running throughput measurements. Other launch modes still
require their own full qualification. A rebuild can invalidate the launcher's qualification
receipt and incur its full control run even when the snapshot is compatible.

## State and compatibility

Start a fresh session for the `services43-np-callbacks` epoch. Earlier scoped
checkpoints are incompatible. Checkpoints preserve NP registrations and
pending notifications. Saving during guest NP callback delivery stops with
`checkpoint_pending_np_callback`. Choose a trigger outside the callback.

The archive is local and versioned. Its first 32 bytes are a SHA-256 identity
over the executable and loaded dependencies, their names and sizes, the
schema, runtime ABI, service epoch, CPU backend, guest and host architecture,
and the planned binding table. The host executable hash and Git revision are
intentionally excluded. The loader rebuilds callback slots, tree references,
provider dependencies, trap targets and immutable image data. The engine
checks the Unicorn version, layout, protections, tail and executable bytes.
A trailing SHA-256 covers identity and payload. Load verifies a private copy
before decoding. Save uses a private temporary file and publishes by hard
link after flushing. Use a local filesystem supporting hard links.

Only load trusted files created locally. The checksum detects accidental
damage and carries no authentication. Keep app0 unchanged. Open files and
registered paths are revalidated by type and size, and directory listings
are compared. Same-size changes to non-module assets can go undetected.
Guest mappings use 64 KiB zero elision. Register transfers use architectural
values instead of Unicorn context bytes. Thread stacks, TLS, heap and GPU
buffer contents live in guest mappings. Scheduler queues, pending imports,
callback frames, allocator metadata, file cursors, handles, AGC state and
queue serials have separate logical records. Monotonic times are relative
to a common epoch. The host watchdog restarts. Real time, external file
changes and scheduling races remain observable.

When changing the runtime, update the identity in `run_live_session` for any
change to the wire layout, guest ABI, configuration or semantics affecting
the saved prefix. Give each new mutable provider a checkpoint method and add
it to the state visitor. Adding an instruction or implementing a previously
unhandled call can keep the same epoch when the saved prefix and guest
linkage are unchanged. Changing trap placement requires recapture. A
different host build alone does not require recapture.

The design borrows logical event identities from AnyPS5 at 7251c7a8
(`libSceAgcDriver/Graphics/include/CommandCheckpoints.hpp` and
`Execution/include/SubmissionSnapshots.hpp`). Those GPU diagnostics do not
provide a guest save format. An in-process copy-on-write snapshot would
retain backend resources and depend on the same executable. This version
uses disk snapshots so a new process can reconstruct those resources.

Legacy checkpoint boundaries require a paused Unicorn or checked primary FEX dispatcher
with no outstanding GPU work. Unsupported modes include generated ARM owners,
cold compilation, FEX AOT, inversion, Rosetta, native block execution,
external controller sources, asynchronous Metal queues or mid-instruction
snapshots. Limits include 65 CPU contexts, 2 GiB of guest mappings, 131072
mapping records and a 3 GiB file. Other launch modes keep their existing
execution paths.

The 65 contexts cover the main thread and up to 64 worker slots. The
first 64 creations retain their original layout. After that, the scheduler
can reuse a slot after a detached exit or a consumed join. Exited joinable
workers still own their return values until a join consumes them. Recycling
retains the guard page, remaps the stack and moves TLS to a fresh address.
The old FS handle never identifies a new worker. The session can issue
up to 2^24 additional FS addresses before reporting resource exhaustion.

The saved creation counter now also identifies the next TLS address. The
wire layout is unchanged. Existing snapshots through the first 64 creations
remain readable. Older binaries reject counters above 64. On resume, the
loader checks worker addresses, identities, active counts and errno slots
before recycling any mapping. The generated `runtime.scoped_recycle_live`
test saves during worker 80 and verifies the remaining guest joins against
a cold launch.

For larger workloads, pass `--extended-mappings` with `--execute-session`
or its `--execute-scoped` alias. On a fresh launch the secondary heap grows
from 16 MiB to 64 MiB. The primary heap stays at 16 MiB. To restore a
checkpoint from this larger heap, supply `--extended-mappings` again.
Older compatible snapshots keep their original heap layout even when
restored with the option. Start fresh to use the larger heap.

The extended mapping profile also changes the direct memory budget.
This raises the direct mapping allowance from 1.5 GiB to 3 GiB and allows
4 GiB of guest mappings, 262144 mapping records and a 5 GiB archive. The
host selects these limits on each launch. Earlier compatible checkpoints
can be used to start an extended run. Supply the option again to restore
a checkpoint exceeding any default limit. Zero-filled pages still count
toward the guest memory limit. Allow extra host memory for private copies
during restore.

A C++ thread launch must complete its parent and child handshake and
destroy the launch pad before saving (`checkpoint_active_thread_pad`).
Ordinary worker lifetimes can extend beyond that handshake.

A session with an active explicit NGS2 system workspace cannot be saved
(`checkpoint_active_ngs2`). The archive does not include rack or voice state.
Save before system creation or after the module has fully unloaded.

A context or packet allocator callback must return before saving. A save
requested inside such a callback fails with `checkpoint_pending_agc_growth`.
Select the import that requested growth or a later completed submission.
The archive records guest packet counts and the last retirement kind.
The `retired_dma` counter counts guest `DMA_DATA` immediate scratch writes.
On Apple Silicon the CPU publishes the checked dword directly into the
guest mapping. This path uses no host DMA engine or GPU copy queue.

Recapture earlier archives after changes to the allocator callback ABI
or to the mapping records used by `sceKernelVirtualQuery`. The query
provider covers scoped VM reservations and their installed direct mappings.

The `video-ranges-v1` checkpoint identity requires a fresh session. Earlier
checkpoints have no slot range. Restore validates the primary port, the
contiguous range within slots 0–15, the surface layout, disjoint storage,
GPU read access for every surface and membership of any active slot.
The configured output mode stays independent of the registration.

The scoped graphics epoch records the active display slot, flip argument,
timestamp, indexed flip count and the supported compute, pixel and vertex
user register banks, including which slots have been written. The graphics
queue stores 32 pixel and 32 vertex slots. The reader accepts the previous
20/8 layout and marks the additional slots unwritten. A submission checkpoint
follows publication of all validated stores and the virtual flip. It does not prove that any visible
pixel changed. The `indexed_flips` counter counts committed guest
flips only. A uniform clear or logo background can fill a display slot and
still leave the game without a recognizable image.

After the initial graphics submission, the scoped renderer accepts a
self-contained indexed pass with verified shader bindings and full opaque
coverage on the first draw. It renders into shared Metal storage, tiles
the result for the registered guest surface, then commits the surface,
compression mask and labels together before advancing the display slot.
A register-only update followed by releases also publishes its register
changes only after successful label writes. Draws that require unsupported
inherited graphics state still fail explicitly.

An indexed pass can begin with independent compute image stores. The
runtime verifies the registered compute program, grid, complete tile extent
and float4 input. It fills uniform RGBA8 or BGRA8 textures in shared host
memory, with a 4 MiB limit per dense image and 8 MiB total. A dispatch
requires a flush and global acquire. The journal rejects overlapping stores
and writes that alias a draw input. Compute results, attachment and labels
commit together. Register restores followed by synchronization and a
terminal interrupt can complete without counting a flip.

A compute-only graphics submission can also copy between compatible
single-mip Standard64KB integer images. The runtime validates the registered
shader, constant range, destination descriptor, bounds and array layer.
It preserves pixels outside the copy rectangle and tile padding. These
submissions retire without a display flip.

Independent formatted buffer fills may share a final flush and global
acquire before indexed drawing. The single-component R32_UINT view writes
one dword per record even when the shader loads four components. The
journal preserves record gaps and checks the entire written allocation
against immutable inputs before publishing the batch.

A bounded offscreen pass accepts a verified full-coverage quad with
16-bit indices and nearest-clamp sampling of a 128×128 tiled RG16F texture.
It applies two independent red-channel masks and scalar adjustments per texel,
then clamps and rounds the two outputs toward zero in binary16. A
validated barrier precedes a full linear-to-tiled integer copy. The copy
reads the staged linear attachment and retiles it before later sampling.
The registered pixel header must agree with the active float mode and
enable DX10 clamp. Both writes remain pending until the submission succeeds.

For ordered frames with automatic draws, supply `--shader-library DIR`
to `--execute-session`. Add `--shader-requests NEW_DIR --shader-exporter DIR`
for on-demand compilation and optionally `--shader-store ABS_PRIVATE_DIR`
for a persistent cache. Keep these directories private and outside the
repository. The library opens only on the first supported automatic frame.
Use the same shader mode when saving and loading checkpoints. This mode
also records the graphics suspend serial needed to accept a reset-free flip.

The queue recognizes a nonblank flip with automatic draws after a reset
or immediately after a graphics suspend. Ordered replay requires registered
programs, a supported primitive stream, verified scalar inputs and a tiled
display target. Linear RGBA8 samples come from paused guest mappings.
A rejected draw, missing binding or invalid completion stops publication
of the entire frame, including its labels and flip.

The indexed renderer and realtime shader library share relocated header
checks and cache prepared register pairs for one immutable submission.
The indexed renderer verifies both stages against paused memory and
checks the current stream, matrix, controls, texture and mask on each draw.

The indexed stage caches start empty. The vertex decoder checks either
two clip-space fetches from an immediate descriptor or four metadata-driven
fetches, an affine transform and linearized tint. The latter uses the common
stream selected by the current four attribute records. Fragment validation
tracks the sample and interpolated channels through the control branches,
mask equations and packed RGBA export. It also accepts the simpler
interpolated product for a single clamped texel. Only validated stage
results are reused. The mask variants require 512×512 or 512×256 images
with ten mip levels or a 128×128 palette image with eight levels.
Unsupported instructions or bindings stop the submission before it
publishes writes.

Large scoped CPU copies may span adjacent direct mappings. Each operand
must stay within one reservation and be mapped throughout. The CPU reads
the source before issuing a single checked write. Overlap, gaps and denied
access fail without a partial copy.

Scoped save probes use an empty offline store. A valid open for an absent
slot returns the guest's missing-save error and leaves the output untouched.
The offline store has zero writable blocks. Create requests return
`SAVE_DATA_ERROR_NO_SPACE_FS` with the required block count and an empty
mount point. Restoring a checkpoint does not grant access to host saves.

An explicit submission capture stops before publication. Resource collection
and write planning are diagnostic in that mode. A raw command buffer can
still be saved when a dependency is missing. Check the capture diagnostics
before using a snapshot for offline analysis.

Use `--checkpoint-on-varied-flip` with `--checkpoint-save NEW_FILE` to
stop after the next committed indexed flip containing more than one RGB
color. This compares active BGRA8 pixels within each flip, ignoring alpha
and allocation padding. It starts watching after restore. A hit is a
candidate for visual review and does not imply a recognizable scene.

The scoped CPU dispatch allowance applies from startup to the first
committed surface flip and between consecutive committed surface flips.
Restores retain the unused allowance. Labels and failed draws never renew
it. Checkpoint runs, including windowed continuations, keep an independent
per-run deadline of six minutes by default. Ordinary interactive Automatic
sessions allow fifteen minutes for the first surface flip. Each completed
surface flip starts a new six-minute interval.
An explicit `--scoped-seconds` always sets a fixed limit. Service and
event counters remain cumulative.
