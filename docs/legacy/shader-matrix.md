# Pathless offline shader compatibility

## Checkpoint and scope

Queue 1, sequence 18 appears at submission 17 in the full integrated10
stream and at submission 1 in the late17c fresh-graphics restart. The
restart manifest records frame checksum 1170063401 and ranges checksum
2725228654. Use `gpu_replay "$CAPTURE" --analyze-all` and select the
queue and sequence before comparing packet offsets. A restart can change
the local index. Static validation establishes binding and opcode coverage.
Execution and comparison require separate checks.

The sample contains 13 direct compute dispatches and four distinct code
bodies. All four bodies also occur byte-for-byte in 11 other local captures
of this work, including the full stream. Repeated captures add no new
instruction coverage. Identifiers below are the first 16 hex digits of
SHA-256 over the little-endian instruction bytes from entry through the
decoded S_ENDPGM inclusive. Exclude padding, prefetch space after termination
and embedded metadata. Neither fingerprints nor packet offsets select a
translation.

## Baseline at b4babffb

| Body | Words | Dispatch packet offsets | User SGPR descriptor starts and guest formats | Offline replay backend |
| --- | ---: | --- | --- | --- |
| `558f9e43312b35f9` | 9 | 666 | s0 buffer 20, s4 constants 77 | CPU indexed 32-bit fill |
| `f4d918cff9e09b5e` | 12 | 690 | s0 image 5, s8 constants 77 | CPU R8 UINT array fill |
| `cd4b91f7ad4eb0fa` | 15 | 32, 121, 210, 299, 393, 482, 571, 801, 890 | s0 image 56, 20, 71 or 60, s8 constants 77 | Metal array clear with CPU packing check |
| `0376fa05830c70f1` | 52 | 983, 1011 | s0 image 60, s8 byte buffer 5, s12 constants 77 | CPU pitched RGBA8 UINT volume upload |

### Translation batches

* **Addressing and fill.** All four use V_LSHL_ADD_U32, scalar buffer
  loads and S_WAITCNT. The first three route data through V_MOV_B32.
  The scalar forms use BUFFER_STORE_FORMAT_X with IDXEN or IMAGE_STORE
  with mask X. The vector clear uses a four-DWORD load and XYZW array
  store. The captured image clears cover single texels. Resource formats
  56, 20, 71 and 60 map to RGBA8 UNORM, R32 UINT, RGBA16 UINT and
  RGBA8 UINT respectively.
* **Upload and lane masking.** The volume shader adds S_INST_PREFETCH,
  DWORDX2 loads, scalar compare/select, AND, AND_SAVEEXEC, EXECZ exit,
  scalar multiply, vector unsigned compares, multiply-low, ADD3 and
  ADD_NC with whole-DWORD SDWA forms. Four indexed BUFFER_LOAD_FORMAT_X
  reads feed one XYZW 3D IMAGE_STORE after VMCNT reaches zero. Preserve
  the lane mask before any byte reads. The decoder permits only an exit
  branch to termination.

### Remaining limits

The dedicated offline paths in `experiments/gpu/offline_{fill,clear,upload}.*`
account for every reachable instruction above. The baseline Metal gap covers
four dispatches across three bodies. A generic buffer decoder reporting
`rdna_buffer_order` alone does not establish an unknown opcode. Distinguish
decoder selection, descriptor rejection and queue synchronization errors.

No vertex or fragment body was established by this checkpoint. The
depth-maintenance packet path and a scanout read from display memory
cannot validate a draw or establish a non-black shader-produced frame.
Other branch targets, partial SDWA selections, arbitrary tiling, additional
descriptor layouts and general graphics pipelines remain outside this
evidence. Keep unsupported forms explicit and avoid inferring shader
behavior from the observed display contents.

## Metal integration and replay checkpoints

The replay entry point is `ps5::gpu::offline::compute_kernel(capture, cmd)`
in `experiments/gpu/offline_compute.hpp`. Link `gpu_offline_clear` on Apple.
Pass a const `SubmissionCapture&` with current transaction resources and a
const `CommandEvent&` from the ordered reducer at that dispatch. The event
must still reference its live register state. For an isolated probe use
`offline::isolated_dispatch` only when the packet has a self-contained setup.
The caller owns predicate selection, earlier writes, barriers, clocks and
retirement. A successful call returns an owned `Resource` at the guest target
address. Apply it in order to transaction-local state. Discard the transaction
on `Error`. Never treat inspection or probe results as retired work.

* Static analysis uses `inspect_clear`, `inspect_fill` and `inspect_upload`.
  The resource configuration selects a candidate. Registered code, operands,
  data dependencies, dimensions and descriptors must validate separately.
* Scalar fills now use `offline_fill_metal`. It specializes the proven store
  form and checks every output against the scalar source. Only the changed
  byte needs Metal storage in the aligned single-texel case.
* `offline_upload_metal` emits MSL from the existing upload instruction IR
  with a 256-operation source generation limit. One 8×8 threadgroup computes
  both halves of the guest EXEC mask using shared votes and barriers. The
  reference checks bounds, conversion and duplicate destinations before
  dispatch. Metal returns a pixel index and packed value per lane, including
  an inactive marker. Each must agree before the resource can be returned.
  Source and constant spans use shared Metal buffers because capture vectors
  do not guarantee page alignment or independent page ownership. No staging
  blit or guest DMA engine is needed. The result retains untouched padding.
* The two float graph profiles additionally accept VGPR V_TRUNC_F32 and
  V_RNDNE_F32. Generated fixtures exercise these forms separately. They do
  not appear in the four compute bodies.

The local AnyPS5 reference at `7251c7a` separates RdnaDecoder, Translation,
IntermediateRepresentation and SpirvBackend. Its ISA forms informed the
VOP1 mappings. Its `SpirvImageEmitter.cpp` separates integer image stores
from format conversion. Here register decoding remains in the existing
front ends and the upload backend writes checked integer records directly
for Metal, with descriptor layout resolved by the replay plan.

### Reproduce on private streams

```sh
replay=build/experiments/gpu/gpu_replay
"$replay" "$RESTART" --analyze-all
"$replay" "$RESTART" --probe-compute 1
"$replay" "$FULL" --probe-compute 17
"$replay" "$RESTART" --render --output "$NEW_DIRECTORY"
ctest --test-dir build -R 'gpu[.](offline|rdna)' --output-on-failure
```

For the restart above, analysis found zero issues. The compute probe
matched all 30 baseline write records, including synchronization. Both
captures agreed on the ordered CRC32 values for the 13 shader writes.
The two scalar fills produced 18873510 and 3617033963. The two uploads
produced 3617033963 and 3519419370. Compare synchronization timestamps
only within the same capture. Strict restart replay read a registered
3840×2160 flip from display memory with zero non-black pixels. The next
useful checkpoint needs a producer of visible display contents and its
bound resources. Animal Well submission 963 retained RGBA CRC32 3213887756
and matched the saved PNG byte for byte.

See [offline graphics extraction and AnyPS5 IR coverage](graphics-archive.md) for packaged graphics programs outside the compute checkpoint.
