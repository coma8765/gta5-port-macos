# From a command buffer to the first Metal draw

This guide specifies proposed work for owners B, C and E in [the MVP plan](PLAN.md). At #90, `inspect` can expand indirect register lists and `FrameQueue::submit` still calls `decode_triangle`. The first deliverable is a generated test that produces two distinct draw descriptions from one ordered stream. It can land before a private capture exists.

## B1. Define the decoder output

Extend [command inspection](../../../../src/gpu/commands.hpp) with a state reducer for the guest's PM4 command stream. Keep inspection available to diagnose unsupported commands. Keep synthetic triangle decoding as a separate control.

| Proposed record | Required contents | Lifetime |
| --- | --- | --- |
| Queue state | Register banks, known bits, reset generation, ordering and outstanding writes | One guest queue across submissions |
| Draw description | Queue, sequence, draw index, packet offset, topology, count, target views, viewport, scissor, pipeline state and bindings | Immutable once the draw is encountered |
| Shader request | Stage, code identity, entry offset, mode, interface, specialization and resource layout | Share only when all compilation inputs agree |
| Resource use | Allocation generation, byte interval, view, access mode, visible writer version and readiness dependency | Through last dependent GPU completion |

1. Validate framing and sizes before changing state. Apply direct writes and expanded context (CX), shader (SH) and user configuration (UC) pairs in packet order. Keep banks separate. A register with unknown contents differs from a verified zero.
2. Apply the observed reset mask. Preserve state across submission boundaries where the contract permits it. At a draw, resolve the required fields or report the first missing register with queue, sequence, draw index and packet offset. Unsupported state-changing packets block execution even if inspection can skip them.
3. Freeze the values consumed by each draw. Packet payload spans currently borrow their input. Retain immutable backing or copy the consumed fields before handing work to another thread. Never let a later write change an earlier draw.
4. Begin with a full state copy as the reference. Optimize with dirty register groups and immutable shared snapshots. Deduplicate equivalent pipeline state while retaining both draw events, barriers, labels and flips. Compare the optimized and reference streams field by field.

**Generated acceptance.** Bind a shader through two writes, draw A, update only the scissor and draw B. Verify A is unchanged, B inherits the shader, both reuse the pipeline and resetting the required binding makes a third draw fail. Repeat across two submissions and after overwriting the source packet storage. Run with direct and indirect register writes in opposite orders to confirm last-writer behavior.

## C1. Split shader registration from draw preparation

At registration, synchronously validate the header, entry point, section bounds, stage and program-register pair. Pin the code and a versioned snapshot of its metadata. Return malformed registration errors to the calling service. Queue translation only after validation. When a variant needs draw-time information, carry an explicit pending request to the first dependent draw.

Use a small generated vertex and pixel pair first. Expand the following stages only for instructions and resources observed in a real capture or required by a regression.

| Stage | Work | Failure test |
| --- | --- | --- |
| RDNA decode | Record instruction boundaries, operand widths, branches and source offsets. Build basic blocks and validate target boundaries. | Branch into a literal or truncated instruction |
| Typed intermediate representation | Track scalar and vector values, lane masks, condition flags, control flow, numeric modes, memory effects and exports. | Divergent branch followed by a masked export |
| Resource analysis | Derive descriptor slots, reads, writes, sample types and stage interfaces. Keep dynamic indices and interpretation explicit. | Missing descriptor, wrong view type or out-of-range dynamic index |
| Metal emission | Generate Metal Shading Language and a binding layout. Match vertex outputs with pixel inputs, interpolation modes and output formats. | Valid individual stages with incompatible interfaces |
| Device checks | Probe required precision, denormal handling, fused operations and conversion behavior using small kernels. Gate fast math per tested variant. | Signed zero, halfway rounding and tiny values on the selected GPU |

**Two experiments share one input.** Use direct Metal for the first native path. In parallel, emit SPIR-V for the same small pair, validate the module and test one available route to Metal. Compare compilation latency, output, CPU encoding cost, GPU time and unsupported features on the same device. If the alternate route cannot run, record it as unavailable. A valid module alone supplies no pixel evidence. Keep the second backend optional.

### Bind resources without recompiling every draw

Separate the shader's resource requirements from the resources selected for this invocation. For a runtime image or sampler table, snapshot only bounded, reachable entries at the correct writer version. Validate indices, format, pitch, mip range, component order, filtering and addressing. Translate guest surface layout before sampling if the Metal view cannot represent it directly.

Keep runtime addresses, transient handles and texture contents out of pipeline keys. Include any property actually baked into generated code. Start conservatively. Move a property to runtime metadata only after testing both representations. Two shaders sharing code with different resource layouts must get compatible bindings or distinct variants. Two draws changing only a texture address should normally reuse one pipeline.

## B2. Prove ownership before eliminating copies

Maintain an interval index over shared backing allocations. Two views of the same bytes must observe each other's completed writes even when their guest addresses differ. Use an explicit upload, conversion or readback when the current owner, layout or visibility is uncertain. Stop if no correct transfer is established.

| Generated case | Expected result |
| --- | --- |
| Render to a surface, then sample it through an alias | The sampling draw sees the completed version without an unnecessary CPU round trip |
| CPU overwrites one subrange after submission | Earlier work retains its original bytes. Subsequent draws see the new subrange. |
| Unmap and reuse the same address | A new allocation generation invalidates old views and bindings |
| An indirect count appears zero while an earlier GPU writer is pending | Preserve the dependency. Skip work only after the authoritative count is known and required side effects are accounted for. |
| A capture begins midway through a queue | Require prior state or a self-contained checkpoint. Never infer missing bindings from a previous replay session. |

PS5S v1 describes one submission. If earlier state, alias identity or producer history is needed, add a versioned extension with bounded sizes, state generation and dependency IDs. Keep a v1 reader and explicit missing-state errors. Use local captures only. Publish reduced generated fixtures.

## C2 and E1. Compile in parallel and retire in order

- Keep a shader cache keyed by code, entry, stage, mode, specialization, layout, target capabilities and translator revision. Keep a separate pipeline cache keyed by the shader variants and immutable Metal pipeline inputs. Exclude genuinely dynamic state.
- Coalesce duplicate compilation requests. Bound pending jobs and retained bytes. Give the earliest blocking draw priority. Wait outside scheduler and queue locks. Keep guest-visible submission order even when compilation finishes in reverse.
- Record successful pipeline descriptors and observed frequency in a bounded local journal. Warm frequently used variants in the background on the next run. Validate version, device identity and record length. Ignore a corrupt entry and compile normally. Cache eviction must leave in-flight references valid.
- Use direct Metal draws first. Evaluate indirect command buffers on repeated compatible draws. Split batches at dependencies, target changes and synchronization points. Compare ordering, output and timing before enabling the optimized path.

**Generated acceptance.** Delay compilation for A until B finishes. Place a barrier between the draws. Confirm A precedes B, the barrier remains in place and an error in A cannot produce a successful frame. Repeat with Stop during compilation and reuse the same queue ID in a new session. No stale callback may publish output. Verify the same tests with a cache hit, an invalid journal entry and a cold rebuild.

**Live handoff.** Save the first submission before decoding. Trace the same queue, sequence, draw, target generation, flip and presented drawable through the [MVP acceptance steps](PLAN.md). If the first submission contains only setup, retain its effects and continue to the first draw. Report registration, compilation, submission, GPU completion and presentation as separate events.
