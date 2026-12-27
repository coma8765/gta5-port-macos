# Scoped guest checkpoints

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

For limited disk space, choose an output name ending in `.ps5z` to
compress each block independently. Keep this suffix when restoring.
A compact checkpoint contains the same guest state and digest as an ordinary
archive and requires the same memory budget to load. The reader checks the
expanded size, integrity and compatibility before restoring the guest.
Compression savings depend on the data. A compact file still contains
private guest data.

When both paths use ordinary files on the same APFS volume, the writer tries to clone
the private source checkpoint. It compares each 64 KiB block with the new
serialized bytes and writes changes to the clone. The result is a complete
independent checkpoint with the usual digest. `checkpoint_clone=1` on
stderr confirms that the writer used a clone. If cloning is unavailable,
the writer creates a fresh file. Allow space for a full save if the guest
memory layout changes.

## Selecting the boundary

Use one trigger with `--checkpoint-save`. The export limit, varied flip and
pre-deadline save can be combined. The first boundary reached wins. Counts are positive and cumulative across
restores except for the per-run export and shared flip limits.

| Trigger | Boundary |
| --- | --- |
| `--checkpoint-after-init` | Return from the guest libc heap initializer, or the initial environment call when there is no replacement initializer. Other guest startup work may still follow. |
| `--checkpoint-after-calls N` | Immediately after the scoped service counter reaches N, before the next scheduler selection. |
| `--checkpoint-before-import NID` | Next matching 11-character NID. The scheduler has already selected the thread. The pending INT3 event is included, and the provider has yet to run. |
| `--checkpoint-after-submission N` | After N successful synchronous retirements. A rejected submission or capture-only stop does not retire. |
| `--checkpoint-after-shared-flips N` | After N new committed shared indexed flips in this invocation. Requires `--shader-store` and a dedicated save trigger. |
| `--checkpoint-after-exports N` | After N new shader exports retire in this invocation. Requires a shader request directory and store. |
| `--checkpoint-on-varied-flip` | First committed indexed flip with multiple active RGB colors in this invocation. |
| `--checkpoint-before-deadline` | Save at a dispatch boundary in the last 30 seconds before the six-minute host deadline. A successful save logs `checkpoint_before_deadline=1`. A long dispatch or provider can still hit the deadline before another safe boundary. |
| `--checkpoint-before-event N` | Before dispatch N, counting callback returns, retries and worker exits. Use the failure event printed on stderr by a prior checkpoint run. |
| `--checkpoint-before-failure` | Discover the failing event, then automatically repeat from the original input checkpoint or startup and stop one dispatch before it. |

To advance two displayed frames from a compatible checkpoint, use
`--checkpoint-load FILE --shader-store /absolute/store --checkpoint-after-shared-flips 2 --checkpoint-save NEW_FILE`.
You can also supply `--shader-requests /absolute/new-directory`.
The counter starts at zero after each restore. It counts shared indexed
flips even when the colors are uniform or unchanged. Offscreen submissions,
fallback flips and rejected work do not count. The save occurs at the next
resumable dispatch boundary. Check `shared_indexed_flips_this_run` in the
result. Use this trigger alone, without `--pad-stdin` or capture-only output.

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

If restore reports `checkpoint_missing_equeue_deadline`, load a checkpoint
from before the affected `sceKernelWaitEqueue` call or start from cold.
Older saves can contain a positive timeout parked without a deadline, or
a selected retry awaiting dispatch whose timer origin cannot be verified.
Restoring either as an expired wait could time out the guest prematurely.

When changing the runtime, update the identity in `run_scoped_live` for any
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

Supported boundaries require a paused scoped Unicorn dispatcher with no
outstanding native GPU work. No FEX, Rosetta, native block execution,
external controller sources, asynchronous Metal queues or mid-instruction
snapshots. Limits include 65 CPU contexts, 2 GiB of guest mappings, 131072
mapping records and a 3 GiB file. Other launch modes keep their existing
execution paths.

For larger workloads, pass `--extended-mappings` with `--execute-scoped`.
This raises the direct mapping allowance from 1.5 GiB to 5 GiB and allows
6 GiB of guest mappings, 393216 mapping records and a 7 GiB archive. The
host selects these limits on each launch. Earlier compatible checkpoints
can be used to start an extended run. Supply the option again to restore
a checkpoint exceeding any default limit. Zero-filled pages still count
toward the guest memory limit. Allow extra host memory for private copies
during restore.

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

The scoped graphics epoch records the active display slot, flip argument,
timestamp, indexed flip count and the supported compute, pixel and vertex
user register banks, including which slots have been written. Recreate
older archives from startup. A submission checkpoint follows publication of
all validated stores and the virtual flip. It does not prove that any visible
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
16-bit indices and nearest-clamp sampling of a uniform RG16F texture.
It applies two independent red-channel masks and scalar adjustments,
then clamps and rounds the two outputs toward zero in binary16. A
validated barrier precedes a full linear-to-tiled integer copy. The copy
uses the newly computed values. Both writes remain pending until the
display pass succeeds. Nonuniform source textures require a separate
sampling implementation and fail explicitly.

The indexed renderer matches registered vertex and fragment programs
before selecting a Metal implementation. Supported masks include 512×512
and 512×256 images with ten mip levels and a 128×128 palette image with
eight levels. A valid texture descriptor alone cannot select a shader.
Unrecognized shader pairs and unsupported effects stop the submission.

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

To inspect the exact active slot at a saved boundary, including a transient
flip that may disappear on resume, run the following with the same mapping
and shader-store options used to save the checkpoint.

```sh
build/ps5_live "$GAME" --execute-scoped --checkpoint-load "$STATE/flip.ps5state" \
  --capture-restored-display "$NEW_PPM"
```

After validating the restore, the runner reads the registered tiled BGRA8
surface before processing any pending guest work. It writes a private P6
file at a new path even for uniform RGB and exits with
`restored_display_saved`. A blank or absent active slot fails with
`no_active_display`. No flip is retired. The cumulative execution and flip
counters reflect the checkpoint and `varied_flip_detected` stays false.
Use this option headlessly without pad input, observation, shader requests,
checkpoint saving or other captures.

For the next varied image after launch or restore, use
`--capture-varied-flip NEW_PPM` with an optional `--checkpoint-load FILE`. After each indexed flip, the scoped runner reads
the active registered tiled BGRA8 surface from committed guest memory.
It skips uniform RGB, writes the first varied image as a private binary
P6 file and exits with `varied_flip_saved`. At 3840×2160 the file takes
about 24 MiB. The output path must be new. This mode excludes checkpoint
saving and submission or stream capture. It can be used with pad input.
A varied image can still be a loading screen.

Compare private captures offline in explicit review order. Keep both the
images and the JSON report private. For example, from the repository root:

```sh
python3 -B tools/compare_flips.py 001.ppm 002.ppm 003.ppm > review.json
```

`candidates` lists one-based indices into `frames`. Each entry records the
path, dimensions, full-file SHA-256 and any exact solid RGB value. Repeated
hashes point to the first occurrence, even across intervening frames.
Only the writer's exact P6 header and RGB byte count are accepted. A bad
input stops the command before it prints a report.

For each new nonuniform image, the tool averages RGB over a grid of up to
16 × 9 tiles. It compares with all earlier candidates of the same dimensions
and reports the nearest index and mean absolute difference over tile
channels (0–255). The first such image becomes a candidate. Later images
within `--threshold` (default 2, inclusive) are marked `similar`. This
heuristic depends on input order. Even at zero, tile averages can hide
small text, selection changes or rearranged pixels. Review all unique
nonuniform frames (both `candidate` and `similar`) when those details matter.
A human must inspect the originals to identify content. Separate captures
alone cannot establish timing or input responsiveness.

The scoped indexed path can retire a contiguous batch of blocking guest
memory copies after rendering and before the wait for an existing display
surface. Each endpoint needs an exact, disjoint snapshot in one GPU-visible
mapping. The live CPU stages the bytes in the shared-memory journal and
checks the snapshots again before committing. The parser caps a batch at
128 copies and 4 MiB. The journal also charges releases and ordinary image
writes against its 4 MiB allowance, so the total can still exceed that
limit and fail atomically. Offline execution without this journal rejects
the batch.

The scoped CPU dispatch allowance applies from startup to the first
committed indexed flip and between consecutive committed indexed flips.
Restores retain the unused allowance. Labels and failed draws never renew
it. Service and event counters remain cumulative. Ordinary headless runs
and checkpoint saves retain a separate six-minute wall-clock limit.
Interactive windows and scripted input captures use the progress rules below.

### Indexed submission register history

For a scoped session with a trusted local compiler store, pass
`--shader-store /absolute/path` at every step, starting before the first
submission. The store contains one directory per lowercase SHA-256 of the
encoded PS5S submission or, for extended inputs, the
[complete frame and range identity](../tools/anyps5/README.md#indexed-queue-export). Each directory contains the pair manifests described
in [offline replay](offline-gpu-replay.md). Treat these files as executable
host input. The guest cannot choose the store directory.

Only a shader-store save appends the versioned graphics register history.
The archive checksum includes the trailer, queue serial and submission count.
Ordinary saves omit the history trailer. Both modes write version 3 of
the queue register fields. Each asynchronous compute queue now has 16
independent user words and presence bits. A compute register prefix followed
by non-interrupting releases updates that bank after all label writes succeed.
Older binaries cannot read these saves. Restoring version 2 preserves the
32 pixel and 32 vertex user words. The original 20/8 layout leaves the
extra graphics slots unwritten. Both older formats start with empty
asynchronous banks.

A legacy checkpoint from before
the first submission can start a chain. A later legacy checkpoint lacks the
prefix needed to verify inherited raster state and cannot authorize this
offscreen path. Loading a new checkpoint and saving without the store also
drops this evidence. A diagnostic trace alone does not persist it.

The observer tracks possible register banks across conditional calls. A
pending bank is published only on successful retirement. Unreadable tables,
invalid context stacks and disagreement with required defaults prevent use
of the new path. If a supported indexed input needs a missing shader pack
and `--gpu-capture-dir` is enabled, use `pack-input/frame.ps5s` in that
directory and pass
`--ranges pack-input/ranges.bin` only when present. The numbered journal
entries can include earlier queue state and have a different identity.
The extra files are private compiler inputs and do not add a replay event.
If saving the input fails, restore immediately before the affected submission
and start a new single-submission capture directory. A successful offscreen write does not advance display flips.


For indexed chains that request presentation in a child buffer, the shared
Metal path renders batches in issue order. The runtime verifies the physical
command buffers and live snapshots before committing the final color planes,
compression metadata, scratch and release labels in one journal. Only then
can it advance the video slot. A committed flip can still be uniform.

A tagged compute wait can leave one validated volume clear pending. Its
queue serial and preceding timestamps have been issued, but retirement,
image stores and completion writes require a matching guest label. Other
queues may progress independently. With a shader store, an outstanding
volume clear uses a version 2 register history trailer. It holds the submit
descriptor address, command words and exact registered shader snapshots.
Save and restore verify the queue serial, trap, live commands and program
bindings. Restore resumes at the wait. The engine image already contains
the first two timestamps. Indirect targets are read only after the signal.
A verified zero fill of depth metadata can feed the next graphics submission.
The history trailer stores its exact address and byte count in version 3,
or version 4 when the pending compute job must also be restored. The resumed
job invalidates the fill if its journal touches that range, including keys
and release labels. A new submission consumes the record. The depth load
still checks the live metadata and clear value. Checkpoints with neither
a pending job nor a depth fill retain the version 1 history format.

Use a checkpoint before the job for GPU stream capture. A pending job
requires a shader store and cannot cross a stream boundary. A second
submission on the blocked
queue cannot overtake it. Stream captures record `defer` and `resume`
explicitly. The synchronous offline reader rejects those records.

The scoped shader fusion provider is appended to the runtime catalog.
Titles that previously deferred this import need a fresh startup checkpoint.
The binding identity check enforces this automatically. Fused geometry
programs occupy individual read-only, non-executable GPU-visible mappings
in a reserved 64 MiB window. The engine archive holds their contents and
the existing shader registry holds the exact program and header extents.
Both geometry entries must select the same resident program.

### Controller input after restore

`--execute-scoped --pad-stdin` accepts the same launcher-owned, unlinked
shared pad channel as `--execute-launch`. The file descriptor carries a
memory mapping. It does not accept text. The guest's Read and ReadState
calls consume the same input cursor, including short taps between polls.
A disconnected handle leaves queued input untouched. Without a channel
the scoped controller remains neutral.

A session can load a checkpoint before attaching this input. External
input cannot be replayed during a failure retry or serialized, so the
launcher rejects all checkpoint saves with a live channel.

### D-pad, Cross and Circle taps after restore

From the repository root, `sh tools/test_scoped_pad_tap.sh` builds the
standalone driver and checks it against a synthetic reader. For example,
to queue Down on the third connected poll after restore, run

```sh
build-pad-test/scoped_pad_tap down 3 build/ps5_live "$GAME" --execute-scoped \
  --pad-stdin --checkpoint-load "$STATE/startup.ps5state"
```

Choose `up`, `down`, `left`, `right`, `confirm` (alias `cross`), or `cancel` (alias `circle`)
and a one-based press poll from 1 through 31. The driver preloads the shared channel
before replacing itself with the launcher. In this example polls 1 and 2 are neutral, poll 3 is
Down, and poll 4 and all later polls are neutral. As in the interactive
window, directional taps send both the D-pad button and full left-stick
deflection in the same direction. Releases recenter the stick. Confirm, Cancel
and neutral leave both sticks centered. The release must fit
within the channel's 32 retained changes. Read and ReadState share the
count. Disconnected reads and failed copies do not advance the delivered
sequence. Polls need not coincide with frames. Timestamps still come from
the live input source.

For a round trip, pass a comma-separated list such as `down,up 1`. This
queues Down, release, Up and release on polls 1 through 4. Each action uses
two polls, including `neutral`, which inserts two polls with no buttons
pressed. The last release must fit by poll 32, so the driver accepts up
to 16 taps starting at poll 1. It rejects empty entries, unknown actions
and overflow before launching the guest.

For a submenu check, `down,confirm,neutral,cancel 1` delivers Down on
poll 1, Cross on poll 3 and Circle on poll 7. Polls 5 and 6 allow time for
a transition. Verify the resulting selection from the captured display.

To check that both transitions reached the display, capture a Down-only
run and a Down-then-Up run from the same state. Allow time for queued
draws to reach presentation. A capture on the release poll may still
show the previous selection.

To compare a tap against a neutral run, restore the same compatible state,
keep shader and mapping options identical and choose two new private paths.
For example, run the following with `$OUTPUT` outside the repository.

```sh
for action in neutral down; do
  build-pad-test/scoped_pad_tap "$action" 3 build/ps5_live "$GAME" --execute-scoped \
    --pad-stdin --checkpoint-load "$STATE/menu.ps5state" --observe-pad-deliveries \
    --capture-after-pad-poll 4 --capture-varied-flip "$OUTPUT/$action.ppm"
done
```

`neutral` queues the same number of samples with no buttons pressed.
`--observe-pad-deliveries` requires `--pad-stdin` or `--window` and enables
private stderr diagnostics for the first 32 successful connected writes
of this invocation. Each line gives the one-based `pad_delivery` ordinal,
the decimal D-pad mask `directions` (Up 16, Right 32, Down 64, Left 128),
the cumulative `indexed_flips` at delivery and the Cross bit `confirm`.
A held Circle adds `cancel=1`. The capture gate waits for both buttons and the D-pad to be released.
For `confirm 3`, expect `confirm=1` on delivery 3 and `confirm=0` on delivery 4.
For the Down example, check that delivery 3 has
mask 64 for Down and 0 for the control, and delivery 4 has mask 0 for both.

`--capture-after-pad-poll N` (1 through 32) requires `--capture-varied-flip`.
It checks only newly retired flips after at least N successful connected
writes and while the last delivered sample has the D-pad, Cross and Circle released.
It also works with the default neutral controller. It neither enables logging nor
polls the controller itself. With `--pad-stdin`, a committed indexed flip
after a new delivery starts another six-minute interval for the session
and its shader request wait. The export worker keeps its own request limit
and idle timeout. Once the requested poll is reached, later flips cannot
renew the interval. Flips without a new delivery never extend it.
Interactive windows and scripted pad captures credit time spent on
synchronous shader export and replay only after the submission retires.
This credit is capped at 24 minutes per six-minute interval. It cannot
revive a deadline, reset CPU dispatch limits or extend a stalled export.
Checkpoint saves and the default neutral controller retain the original limit. Compare the
two captures visually for an actual selection change. A successful write alone cannot establish that the menu reacted.

### Interactive indexed presentation

Run `ps5_live --window IMAGE --execute-scoped` with the same mapping,
shader store and optional checkpoint load arguments used for headless
execution. The window supplies the shared keyboard pad channel, so omit
`--pad-stdin` and checkpoint save options. Closing the window cancels
execution. The window has six minutes to reach its first committed indexed
texture and six minutes between such flips. This interval measures guest
progress even if macOS drops a drawable. Blank frames and offscreen work
do not renew it. A window with `--capture-varied-flip` keeps its original deadline.
An expired interval cannot be renewed.

With `--observe-pad-deliveries`, the window also logs D-pad, Cross and Circle
transitions after poll 32. For each indexed texture whose command buffer
completes successfully and whose drawable reports a positive presentation
time, look for `WINDOW presented_seq=… poll=… indexed_flip=… shared=…`.
The poll is the latest successful connected write at submission. A queued
draw may reflect earlier input. Confirm a selection change visually.
Blank, dropped, failed and unconfirmed frames do not produce receipts.

Only a completed indexed flip supplies a display texture. The presenter
reads the selected BGRA8Unorm texture on the same unified-memory device
after guest writes and flip retirement. Offscreen attachments never go
to the window. A later blank flip clears the view. The initial
non-indexed submission has no presentation texture. Window drawable
completion is separate from the guest flip counter.

### Prepare missing indexed packs during a scoped run

Use `--shader-store ABS_DIR --shader-requests NEW_ABS_DIR` with
`--execute-scoped` to pause at a supported indexed pack miss. The store
must already exist. The runtime creates the private request directory.
Start one worker in a second shell with the same two absolute paths.

Use a fresh shader store after changing the compiler or shader request
adapter. The indexed identity covers the captured commands and resources.
An older pack can match that identity even if the adapter previously omitted
a fragment input. For example, a layered color lookup table needs the
rasterized slice in the fragment ancillary input. Regenerate those packs
and restore a checkpoint from before the affected draw to verify the change.

The scoped guest performance counter excludes the interval from publishing
a new compiler input through successful export while all guest threads are
paused. Checkpoints preserve the adjusted counter origin. Existing packs
and ordinary guest sleep keep their usual timing. Host deadlines, scheduler
timers and GPU timestamps continue to use their own clocks.

```sh
python3 tools/anyps5/indexed_export_worker.py \
  --requests "$REQUESTS" --store "$STORE" \
  --first-draw "$FIRST_DRAW" --translate-stage "$TRANSLATE_STAGE" \
  --spirv-val "$SPIRV_VAL" --limit 16 --idle-timeout 120
```

Supply absolute paths to trusted host tools. The worker defaults to one
export. To bound new compilation work, use the same positive count for the
worker’s `--limit` and the guest’s `--checkpoint-after-exports COUNT` with
`--checkpoint-save NEW_FILE`. This saves at the next safe boundary after the
specified number of newly exported packs have retired. Existing store hits
do not count. The count starts at zero on each invocation. Combine with
`--checkpoint-on-varied-flip` to stop at either event. Check
`retired_exports_this_run` and `varied_flip_detected` in the result. The
latter is only measured when the varied flip trigger is enabled.

An idle worker exits after the specified number of seconds. The session
deadline still applies while the guest waits. If the worker exits early,
a later request can wait until that deadline or cancellation.

Each request contains exact private guest snapshots under their capture
digest. Keep the request directory and store out of source control. The
worker verifies the digest, compiles the declared draws and grids and
publishes the pack before signaling readiness. The normal loader validates
the published artifacts. Compilation failure stops the submission. No
request is made for an existing pack or an incomplete capture. Omit
`--shader-requests` to retain the previous missing-pack behavior.

### Direct indexed display batches

An indexed root can wait for the registered display slot, draw several
times into the same tiled color and CMASK surfaces, then flip. A single
shader pack covers every draw in issue order. An acquire between these
draws would start another display pass and is rejected. The shared journal
rechecks the command bytes, immutable shader allocations, indices, tables,
labels, and any guarded child before publishing one final surface version.

For these direct batches the launcher selects the shared path when a
complete capture has a matching shader-store directory. Without a complete
capture or matching pack, the previous renderer still requires its own
independent checks. A selected pack that fails validation or execution
cannot fall back. The existing child-chain and offscreen pack requirements
are unchanged.

`indexed_flips` includes earlier checkpoint history.
`shared_indexed_flips_this_run` counts only shared indexed flips committed
since this launch. Its subset `direct_indexed_flips_this_run` counts
direct display batches. None of these counts measures visible content.
`specialized_indexed_flips_this_run` counts successful presentations
through the compatibility renderer since launch. To verify shared coverage,
require at least one shared presentation and zero specialized presentations.
For a resumed session, compare the sum of shared and specialized counts with
the increase in `indexed_flips`. Direct batches are already included in shared.


A single full tiled image clear followed by a compute flush and global
acquire can precede the display wait without an intervening offscreen draw.
The live journal rechecks the clear program, geometry, destination and
output bytes independently. This path counts as shared when used and
does not increment the direct batch counter.
