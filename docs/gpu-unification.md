# Shared GPU submission path

A submission can update an attachment without presenting it. The queue owns
register state and resource versions. Presentation owns the display slot,
flip count and frame interval. An offscreen completion must leave all three
display properties unchanged.

## Guarded work before a flip

An indexed display submission can reuse its selected slot several times
before a single flip. The first two waits surround the mask clear and
base draw. Each additional phase starts with an acquired metadata guard,
executes one or more independently acquired draw batches, then confirms
the same slot. Preserve every wait offset across command buffer growth.
A wait alone cannot make pending GPU writes visible.

Match each draw to the base color and mask attachments. Intermediate
offscreen passes must use disjoint owned planes. Recheck their output
extents before staging any writes. The final overlay loads the latest
acquired display version and ends at the guard preceding the flip.
The live queue decodes the stream again and compares the wait sequence
before publishing the journal.

## Current interfaces

- `CommandReducer::reduce_indexed` decodes self-contained index state,
  multidimensional grids and synchronization packets in issue order. Each
  operation retains the register state from its position in the stream.
  A failed decode leaves the reducer unchanged. Use a speculative copy of
  the queue reducer until execution and publication succeed.
- `OrderedSubmissionReplay` plans supported fills and non-indexed draws
  without a display registration. `OrderedFrameReplay` adds the flip,
  registration and final writer checks. Both use the same surface history.
  Plan completion alone never authorizes a guest write or queue retirement.
- `bind_indexed_program` checks relocated header sections, register pairs
  and the selected code allocation. `graphics_users` reads the declared
  nonlegacy primitive or pixel register bank. A matching header alone
  provides no proof of live ownership or shader execution.
- `native_metal_stage.hpp` checks Metal entry points and builds pipelines
  for both compiled artifacts and translated modules. Each caller remains
  responsible for its own reflection and binding ABI.

## Cutover work

1. Bind indexed steps to the shared ordered planner. Resolve index bytes,
   vertex streams, constants, textures and programs from owned ranges and
   register snapshots. Preserve the supplied target extent independently
   of the display extent. Reject unsupported layouts before publication.
2. Carry ordered writes through draw, compute and subsequent draw operations.
   Preserve uncovered pixels and enforce release and acquire dependencies.
   Use shared Apple Silicon memory. Prove consistency of compressed surface
   metadata before exposing a materialized target to another consumer.
3. Publish writes, labels and queue state together. Verify cross-submission
   reads and checkpoint restoration. Count a flip only after a validated
   presentation. Frame lag must never change resource visibility.
4. Retire the specialized display planner in `experiments/live/scoped_indexed_plan.hpp`,
   program allowlist in `experiments/live/scoped_indexed.hpp` and executor in
   `experiments/gpu/scoped_indexed.mm` when the shared path passes the same
   input, image and presentation checks. Keep one production route without
   a legacy switch or an automatic fallback.

Use generated fixtures for malformed packets, aliases, missing barriers,
partial draws and failed publication. Verify both existing and new workloads
from cold startup through menu navigation and input response. Solid fills
and queue progress alone cannot establish a working menu.
