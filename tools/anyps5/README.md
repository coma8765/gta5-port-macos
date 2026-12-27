# First draw compiler bridge

This optional offline tool reduces a real PS5S submission, selects its first draw,
resolves Main/Vertex and Fragment programs, decodes captured vertex descriptors,
and invokes the pinned AnyPS5 recompiler with bounded request memory.
The automatic draw path uses the two-descriptor vertex policy and fails closed
when metadata or owned bytes are missing. It does not render a frame.

Build with an existing x86_64 private compiler slice from AnyPS5
`7251c7a862859da6026950850db2287ae027ba14`:

```sh
cmake -S tools/anyps5 -B /private/tmp/first-draw-build \
  -DCMAKE_OSX_ARCHITECTURES=x86_64 -DCMAKE_BUILD_TYPE=Release \
  -DANYPS5_ROOT=/path/to/pinned/AnyPS5 \
  -DANYPS5_BUILD=/path/to/private/compiler/build
cmake --build /private/tmp/first-draw-build -j4
/private/tmp/first-draw-build/first_draw /private/path/input.ps5s
ANYPS5_NO_SHADER_CACHE=1 /private/tmp/first-draw-build/first_draw \
  --compile /private/path/input.ps5s /private/path/vertex.spv /private/path/vertex.json
spirv-val --target-env vulkan1.1 /private/path/vertex.spv
```

The compiler slice must provide `libshader_recompiler_private.a` and the
glslang SPIRV and glslang static libraries. For builds that require runtime
symbols, supply `liblibc.dylib` in the same compiler build directory.
The capture decoder is rebuilt from this checkout rather than imported from an
unrelated build. The metadata mode never invokes the compiler. Compile errors
return nonzero and retain the compiler diagnostic. Artifact paths are optional;
keep derived shader binaries private with their source captures.

Use `first_draw --pair CAPTURE.ps5s NEW_DIRECTORY` to compile Main/Vertex and
Fragment in one invocation from the same reduced first draw. It writes
`vertex.spv`, `vertex.json`, `fragment.spv`, and `fragment.json` under the new
directory. Use a private parent directory and set `umask 077`. Consume the pair
only after a zero exit and validate both modules. Each sidecar comes from the
same recompiler result as its module and uses schema version 2. The sidecar also records SHA-256 of the
exact capture and emitted module, the guest entry address, and the queue,
sequence, and packet word offset that identify the draw. Push constants use a
separate stage binding with byte offset zero.

The sidecar includes the entry point, draw range, input and varying locations,
vertex attribute V# words, per-stage descriptor slots and guest descriptor
words, specialization constants, and push constants as an ordered byte array.
Descriptor kind, role, and image shape are enum ordinals from the pinned
Recompiler.hpp. Guest storage-buffer descriptors contain four dwords per
element. The per-element read, written, and atomic arrays carry the compiler's
classification. A nonzero read bound is in bytes. Guest buffer alignment offsets
are packed as bytes starting at `memory_offset_dword * 4` in the stage push
constants when push constants are present. A renderer must map that ABI and the
descriptor arrays through its SPIR-V translator and verify backing ranges
against the captured resources before issuing the draw.

## Indexed queue export

Run `first_draw --indexed-pair CAPTURE.ps5s DRAW_ORDINAL NEW_DIRECTORY`
for a zero-based indexed draw in an offscreen submission. Only indexed
draws advance the ordinal. Both stages use the same immutable register
state and declared user banks. The adapter checks selected indices and
reads vertex streams via the relocated primitive header and its semantic
table. Required data must be present in the supplied capture. Unavailable
state, missing bytes and unsupported fetch modes fail closed.

If the submission has extra resources, run
`first_draw --indexed-stream-pair FRAME.ps5s ranges.bin DRAW_ORDINAL NEW_DIRECTORY`.
The ordinal counts indexed draws across physical command buffers in issue
order. Each stage records the segment address, local packet offset and
global ordinal. Missing ranges, ambiguous aliases and truncated inputs
are rejected before compilation.

To compile multiple draws and grids from one extended capture, pass
`--batch-stream` to `indexed_pack.py` or `indexed_export_worker.py`. Both
use `first_draw --indexed-stream-batch FRAME.ps5s ranges.bin DRAW_COUNT GRID_COUNT NEW_DIRECTORY`.
Rebuild the host compiler before enabling this option. The adapter decodes
the capture once and exports the requested prefixes in queue order with
independent zero-based draw and grid ordinals. Each count may be 0–4096
and at least one must be positive. Standalone frames keep single-pair export.

For repeated indexed correctness checks across worker restarts, optionally
give `indexed_export_worker.py` an existing owner-only `--translation-cache DIR`
separate from the request queue and store. Use one worker per cache. Supply
the same private random 32-byte `PS5_INDEXED_TRANSLATION_KEY` as 64 lowercase
hex digits in each worker's environment. Keep the key outside the cache.
The worker removes it before invoking tools. Use a fresh directory when
rotating keys or changing external tool dependencies.

On clean exit the worker atomically saves up to 256 validated MSL and ABI
pairs totaling at most 64 MiB. The cache authenticates their contents but
does not encrypt them. An invalid snapshot stops worker startup. Reuse
requires matching SPIR-V, stage, validation target, flags, tool paths and
bytes, worker and packer sources, host and environment. Use trusted tools
with fixed dependencies. Each capture still regenerates SPIR-V, bindings
and manifests and checks the resulting reflection. Omit the option for
the usual process-local cache.

For diagnostic recovery, set `APS5_SKIP_INVALID_INDIRECT_REGISTERS=1`
on both the scoped runtime and the export worker. This opts extended streams
into a limited version of the AnyPS5 invalid-list policy. Only indirect
context offsets exceeding 16 bits after excluding bits 28–30 are ignored.
Previously bound values survive. Unbound registers stay unbound. Direct
writes, shader and user-config lists, valid but unsupported offsets and
memory checks remain strict. The runtime reports skipped pair counts and
only permits recovery on single-segment offscreen or existing-display passes.
Treat these results as approximate. Unset the variable for strict validation.

The raw compiler writes into a new staging directory. Use the Python tools
for publication. They check the exact member set, validate each module,
translate it and check its reflection before publishing the whole pack.
A failed batch never retries through the single-ordinal compiler.

For a compute dispatch in the same stream use
`first_draw --indexed-stream-grid FRAME.ps5s ranges.bin GRID_ORDINAL NEW_DIRECTORY`.
The zero-based ordinal counts dispatches only. The adapter requires direct
group counts, complete declared user data and a registered compute image.
It emits `compute.spv` and `compute.json`. Validate the module with
`spirv-val --target-env vulkan1.1` and use `translate_stage` with stage
`compute` to produce Metal source and binding metadata. The dispatch
record describes the guest group shape. The Metal ABI records the lowered
local size, which can differ when the compiler maps two guest lanes onto
one host lane. Compute storage arrays can have multiple element views.
When a set and binding repeats, bind the same buffers in the same order
at every reflected Metal slot range, supplying byte sizes for each view
that requests them. Compilation alone cannot authorize execution or writeback.

To package a mixed stream, pass `--grid-count N` alongside the draw
`--count` and `--ranges`. Grid and draw ordinals are independent.
The dispatch metadata records `buffer_active` from the compiler resource
walk and `original_descriptors` before scalar-only normalization. Each
flag corresponds to one four-word guest buffer descriptor. Inactive
entries have no guest address and grant no write permission. These
decisions apply only to the captured state used during compilation.
When the compiler walk can prove all three, the dispatch also includes
`image_active` (sampled and storage images together), `sampler_active`
and `flattened_srt_active`. Image and sampler arrays follow the emitted
binding order and then element order. SRT flags follow dword order.
Inactive elements must contain only zero words. A zero word alone cannot
establish inactivity. Packs without these fields provide no such evidence.
Each `gridN` directory has a separate hash manifest. A failed grid
prevents publication of the whole pack. Preserve queue order from the
capture when consuming the files.

An indexed vertex or fragment module with inactive storage buffers carries
a top-level `buffer_active` array in binding order. The compiler checks the
resource plan against the captured descriptors before emitting this array.
A disabled slot requires a zero descriptor and zero read bound. Metal binds
inert storage with a logical length of zero. For mesh fragment arrays of
25–29 buffers the translator moves the size table from slot 25 to slot 30.
Regenerate packs for these layouts so the shader and ABI agree.

An indexed fragment can also carry paired top-level `image_active` and
`sampler_active` arrays. Images follow bindings 68, 69 and 72 in that
order, then array index within each binding. Samplers follow binding 122.
A compiler resource walk over the same immutable inputs must prove each
inactive entry. Only a 2D image or sampler can be inactive, and active
image masks cannot reference inactive samplers. Metal receives an inert
argument for such a slot. The slot grants no guest memory access.
Without both arrays, every reflected descriptor needs its usual proof.

For indexed pairs pass `--ranges ranges.bin` to `indexed_pack.py`. The
`--sha256` value is the SHA-256 of the five ASCII bytes `PS5I1`, then
the frame and the ranges file, each preceded by its unsigned 64-bit
little-endian byte length. Regenerate older packs for extended captures.
When the extra resource count is zero, omit `--ranges` and use the frame
digest. The indexed probe reports a plan and returns a nonzero status
when a chain requires execution across command buffers.

The output filenames match paired export. The draw object records the
selected index address, width in bytes, first index, count, base vertex,
effective minimum and maximum, and instance count. The selected address
already includes the first index offset. Do not apply that offset twice.
Validate each module with `spirv-val` before translation. A successful
compile does not validate texture contents, draw ordering or presentation.

For independently validated vertex modules from the paired SIMD32 target,
pass `--simd32-vertex` to `translate_stage` after `--scalar-regions`. It
checks a masked register update whose subgroup ballot tests each lane's
own bit. The branch can use the local predicate only when all inactive
results match the bypass values and the body has no observable side effects.
Unproved ballots fail translation in this mode. Omit the option for other
targets and for fragment stages.

For ordinary indexed pairs the packer then appends `--indexed-array-image`
when needed and `--indexed-auxiliary` last for flattened SRT (61 or 126)
or fragment ShaderData (127). Rebuild the translator alongside the packer.
The auxiliary buffer contains one array of uint32 words. The translator
audits constant word loads and records their required extent in
`minimum_dwords`. The packer checks this against the supplied
`guest_descriptor`. The runtime must still match the table to the draw.
The size table stays at Metal buffer 25. Guest storage starts at 1 with
push constants or 0 with spilled ShaderData. The auxiliary buffer follows
the guest storage slots. A zero sampler mask on a binding 69 array element
allows fetches from its declared texture and leaves that texture active.

The input is the pre-submission snapshot. If an earlier operation in the
queue writes a shader dependency, the execution path must resolve that
version before using the compiled stages. Large color planes may reside in
the stream's `ranges.bin` sidecar. Check both color and metadata extents
before materializing compressed inputs.

## Ordered frame export and renderer contract

`first_draw --frame CAPTURE.ps5s NEW_DIRECTORY` reduces the capture once and
emits `frame.json` with one row per automatic draw, in packet order. Use the
same private directory and `umask 077` precautions as for the paired tool.
A successful process exit means every row has both stages and passed the
exporter's input checks. Exit 3 means the manifest contains diagnostics or
unavailable stages. Exit 1 means the capture or export failed. A consumer
must require a complete, parseable manifest, including the final counts.

Each row identifies the draw by ordinal, packet word offset, vertex count
and first vertex. The frame identifies the origin, submit PC, queue,
sequence, pinned compiler revision, and SHA-256 of the exact PS5S bytes.
Check these fields against a fresh reduction of the input. A renderer
should never match rows by ordinal alone. Both stage entries must match
the draw's bound guest program addresses. Stage JSON retains the paired
tool's version 2 reflection and draw identity and names the capture and
module hashes. Validate each SPIR-V module and match its bytes, hash,
word count, execution model and entry point before use.

Stage compilation reuses an exact capture-local key for the pinned
plain Vertex/Fragment route. It includes the verified code/header
identities, the compiler's stage context, active linked stage and user
words, descriptor context and binding layout. The capture is immutable
for the lifetime of the cache. Independent stage keys form the pair ID.
The fully reflected inputs stay specific to each draw even when module
bytes are identical. The same SHA-256-named SPIR-V file can serve multiple
rows. Keep each row's reflection when binding resources for that draw.

The row has one of these statuses.

- `available` has both modules and passed the exporter's varying and
  captured static-input checks.
- `blocked_inputs` has both modules, with inputs or varying linkage
  still unresolved. The reasons and, when available, guest byte ranges
  are in `missing_or_unsupported_inputs`.
- `unavailable` is missing one or both stages. Inspect the row's input
  diagnostics and stage `error` values. An error response retains its
  ordered row and never stands in for a module.

The `pair_id` is SHA-256 of the concatenated ASCII capture SHA-256,
vertex request SHA-256 and fragment request SHA-256, in that order.
`metal_translation_manifest` gives the relative handoff path
`metal/<pair_id>.json` for rows with both modules. The exporter leaves
that file to the Metal translation step. The renderer can translate a
`blocked_inputs` row for diagnostics while retaining its input status.

A version 1 Metal sidecar at that path carries `capture_sha256`,
`pair_id`, `status` and `vertex` and `fragment` objects when translated.
Each stage object records the source `request_sha256` and `module_sha256`,
the relative translated artifact path, its `artifact_sha256`, its
`entry_point`, and the translator's resource and binding remap.
Use `status: "unavailable"` with a `reason` when translation fails.
Record translator identity and options with the translation. The
renderer must verify both source identities, translated artifact hashes
and the stage remap. Draw-specific resource addresses and push data
come from the producer's per-draw reflection. Do not construct Metal
pipeline state from a pair ID alone.

The exporter's byte-range checks cover vertex payload and reflected
statically bounded guest reads. Dynamic or unbounded reads can still
require ownership checks. Images produced by earlier draws or fills
must be resolved against ordered surface versions, and stage exports
give no dispatch, GPU completion, flip or presentation credit.
`APS5_SRT_DEBUG=1` adds private per-stage trace boundaries for compiler
descriptor reads. Protect that trace as capture-derived data.

Run the offline regression with an authorized capture and a built
`spirv-val` executable. The test independently inspects the draw packets,
checks module and reflection identity for both stages and verifies that
a failed export cannot replace an existing manifest.

```sh
python3 tools/anyps5/test_frame_export.py FIRST_DRAW CAPTURE.ps5s SPIRV_VAL
```

## Offline Metal pack

Use the reviewed SPIRV-Cross build at revision
`d8e3e2b141b8c8a167b2e3984736a6baacff316c`. This optional producer uses
native SPIRV-Cross libraries for discrete macOS MSL 2.3 and the Apple
Metal compiler and linker. Run with an authorized PS5S and its exact
ordered export. Keep inputs and artifacts in private directories.

```sh
cmake -S tools/anyps5/metal -B METAL_HELPER_BUILD \
  -DSPIRV_CROSS_ROOT=CROSS_SOURCE -DSPIRV_CROSS_BUILD=CROSS_BUILD
cmake --build METAL_HELPER_BUILD
python3 tools/anyps5/metal_pack.py CAPTURE.ps5s SOURCE_FRAME_DIR/frame.json \
  NEW_PACK_DIRECTORY METAL_HELPER_BUILD/translate_stage SPIRV_VAL
python3 tools/anyps5/test_metal_pack.py NEW_PACK_DIRECTORY CAPTURE.ps5s SOURCE_FRAME_DIR/frame.json
```

`NEW_PACK_DIRECTORY/pack.json` is the ordered index. Resolve the producer's
`metal_translation_manifest` relative to the **pack directory**. The
stage's source `reflection_path` is relative to the **source frame
directory**. The pack records both the PS5S digest and exact source
`frame.json` digest. The renderer must validate both, plus each
ordered draw's identity, the sidecar hash, the stage request and module
digests, the source reflection hash and the linked Metal artifact hash.

A `translated` row has compatible reflected stage varyings and an
offline-linked metallib containing the two named entry points. A row can
translate while retaining `source_status: "blocked_inputs"`. Resolve
those diagnostics before binding. An `unavailable` row records source
failure, translation failure, ABI rejection or an incompatible pair
interface. It retains any independently translated stages for diagnosis.
Exit 3 means one or more rows are unavailable. Exit 1 means input
verification or pack publication failed. Require a complete `pack.json`.

The ABI records the Metal index of every descriptor array element in its
buffer, texture or sampler namespace. Match each set/binding and array
element against the per-draw source reflection and ordered resource state.
Where present, the SSBO size table takes **the visible byte length after
the binding offset** at the recorded uint index for each element. Read
bounds from reflection are separate. Reserve every buffer index in
`occupied_buffer_indices` before assigning vertex streams. If a push
argument is present, upload the declared block size with the producer
bytes at offset zero and preserve the required active dwords. The
reviewed flat-dword layout permits zero padding past the supplied
payload after all active reads are verified. If the generated function
has no push argument, skip that upload. Match function constants and
stage I/O to the reflected draw state.

Physical artifacts deduplicate only when the source module bytes, stage
and toolchain/options agree. Linked libraries also key both translated
stages. Distinct draw reflection, captures and request identities keep
their own binding records. The pack records translation and offline
linking. Pipeline creation, resource binding, GPU execution and
presentation require separate evidence.

For inter-stage user varyings, the pack compares the original shader
parameter location and source location with the vertex export, checks
scalar type, width and vector size, and checks fragment interpolation
decorations against the producer and the emitted MSL. An emulated
barycentric input is a synthetic varying and needs its own producer.
A numerically matching location occupied by an ordinary vertex
parameter cannot supply that value. Such pairs remain explicitly
unavailable even when their individual AIR files compile.

### Perspective barycentrics for triangle lists

Pass the pinned SPIRV-Tools executables `--spirv-as SPIRV_AS --spirv-dis SPIRV_DIS`
to enable the optional triangle-list lowering. The pack verifies the original
SPIR-V and confirms the pinned compiler's emulated smooth barycentric symbol.
For the supported non-indexed triangle list, it creates a new vertex float3
output, writes one-hot weights in input-vertex order, and moves the matching
fragment input to that free location. Ordinary guest parameters stay at their
original locations. The rasterizer applies center-perspective interpolation
to the three weights. The pack declines custom or per-vertex payloads and
any other synthetic interpolation input it cannot prove.

A lowered pair records `barycentric_lowering` and both original and transformed
SPIR-V digests. Exact verification checks the recorded `vertex_start` and
`vertex_count`. The generated basis uses `basis_offset = vertex_start % 3`.
Experimental shader preparation can reuse the pipeline for another complete
non-indexed triangle list with the same shader inputs and starting residue.
For earlier packs the offset equals the original start, so the new start must
also be at least that large to prevent unsigned wrap. The transformed stages require
no additional textures or buffers. They add one interpolated varying, and
the vertex receives Metal's vertex ID. Keep source reflection associated with
the original module; use the derived Metal sidecar for transformed linkage.

`test_barycentric.py` builds a generated two-triangle control through the
same rewriter. Compile `metal/test_barycentric.mm` with Foundation and Metal,
then pass it the generated metallib and the genuine draw 20 and 22 metallibs.
The test verifies unequal-W perspective weights with a nonzero vertex start
and creates the genuine triangle PSOs using the corresponding attachment
formats. The genuine PSO checks do not draw game pixels.

For a descriptor ownership audit without Metal execution, call
`sample_sources.descriptor_sources` with the active pixel user words,
producer reflection, Metal binding ABI, known direct SGPR offsets and
known SRT windows. The callback must resolve a single complete owned
snapshot for each table. The audit joins descriptors in reflected array
order, validates the image-to-sampler masks and returns each Metal slot
with direct, table or null provenance. It does not materialize textures
or assign surface versions. Run `test_sample_sources.py` for direct,
table, null, incorrect ownership and incorrect sampler controls.

## Dynamic storage proof for a renderer

`prove_dynamic_storage.py CAPTURE.ps5s FRAME.json NEW_PROOF.json --packet-word OFFSET`
requires `spirv-val` and `spirv-dis` (or their explicit paths). It validates the
capture, reflected fragment binding and module identities and proves a narrow
pattern in the unmodified SPIR-V. The dynamic element must be a captured,
read-only type-0 strided storage view. Each dword load must be in the sole true
successor of an unsigned index check against that same element's
`OpArrayLength`, possibly as one term in a conjunction. The tool rejects
pointer escapes, unmatched lengths, and views with insufficient captured bytes.

The proof is separate from the ordered manifest and does not change its
statuses. Consumers must check the four digests and the draw and binding
identities. The Metal translation has to preserve the SPIR-V guard and bind
the proved range at that array element. Its size-table entry must use exactly
`range_bytes`, even if the host allocation is padded. Do not treat an arbitrary
dynamic buffer diagnostic as covered by this proof.

### Preparing a realtime shader index

For a trusted local v2 index and private stores from earlier sessions, run

```sh
python3 -B tools/anyps5/prepare_shader_index.py --base "$BASE_INDEX" \
    --reference "$TRUSTED_EXPORT_DIRECTORY" --store "$SHADER_STORE" \
    --output "$PREPARED_INDEX"
```

The reference directory contains `pack/pack.json` from the exporter you want
to reuse. Repeat `--store` for additional private stores. Keep the referenced
frame directories intact. The index pins the pack digests and does not copy
or compile the libraries. A changed pack fails import. Rebuild the index
after moving or regenerating the inputs.

Use `--shader-library "$PREPARED_INDEX"` for windowed gameplay.
Optimized windows prepare shaders by default. Use `--no-shader-prep`
without a store to disable this behavior. Preparation loads these packs before the first draw.
The runtime reproduces exact keys from each captured submission. Only packs
matching the selected toolchain can supply compatible ranges, subject to
the same translation and range checks as a fresh export. Other toolchains
remain exact-only. The renderer still creates Metal pipeline states on
demand. A previously unseen incompatible draw may still trigger an export.
With preparation disabled, lookup stays exact.

### Reviewed fragment tables

Prepared gameplay accepts an optional trusted audit file named by
`PS5_REVIEWED_SRT_CERTIFICATES`. Leave it unset to retain exact fragment
pointers. Use an owner-controlled regular file with mode 0400, outside the
game tree. The first token is `gfx1010-srt-v1`. Each following record gives
the decimal executable length in bytes, minimum table span in bytes and
lowercase SHA-256 of the little-endian executable from entry through its
final S_ENDPGM. Include every reachable exit block. The file is a local
assertion about instruction semantics. A matching digest alone cannot
establish those semantics.

Audit every control-flow path and overlapping register tuple. The incoming
s28 and s29 values must be used only as the base of constant-offset scalar
loads within the declared span. Reject unbounded branches, indirect uses,
pointer arithmetic and pointer export. Never derive this file from cache
hits or matching screenshots. The matcher requires the reviewed user-data
mode, complete identical table bytes and the vertex-fetch checks. Only
the low pointer word can vary. A missing proof keeps that word in the key.

### Shared Metal optimizations

Rebuild `translate_stage` before generating packs. Both the archive bridge
and the default pack build inline SPIRV-Cross precise arithmetic helpers in
vertex and fragment stages. The pass preserves explicit FMAs, disables
contraction inside the helpers and leaves unrelated functions alone.

The pack builder also promotes fragment storage to the constant address
space when reflection proves all uses are read-only and non-atomic.
Missing access information disables promotion. The pass changes the
address space of the pointer without copying the buffer.

Use `--no-inline-precise-metal-ops` and `--no-constant-fragment-buffers`
together for reference packs or separately to isolate each pass. Rebuild
existing packs and their preloaded index together. Compare full RGBA and
attachment contents before timing GPU work with warmed pipelines.

### Guarded scalar optimization

Pack builds with precise inlining also run a fragment pass on the pinned
SPIRV-Cross output. Use `--no-scalar-regions` to isolate its effect while
keeping inlining and storage promotion enabled. The pack identity and
artifact cache distinguish the two modes. Regenerate the pack and index
before comparing replays with all optional sidecars off.

The pass recognizes scalar FP32 arithmetic and bitcasts in generated MSL.
It tracks finite intervals, sign and a lower bound on nonzero magnitude.
It can remove subnormal handling and unordered comparisons when the
bounds prove them redundant. A pre-sample branch checks positive varying
components in [1/512, 2] and external float bit patterns in [128, 65536].
These are optimization domains. Other inputs run the original arithmetic.
Texture samples stay after reconvergence to preserve implicit derivatives.

After sampling, an independent branch checks for exact positive-zero
channel bits. It propagates zero through arithmetic only when the other
operands are proven safe. Both paths keep the shader's output operations.
The pass skips unsupported control flow, memory traffic and wave operations.
Generated code can grow, and the benefit depends on the input data.
This pass applies to offline Metal packs, including those loaded by replay.
The direct archive compiler does not run the Python pack pass.

### Metal build cache

Pass `--artifact-cache DIR` to `metal_pack.py` to retain validated lowering,
stage and library outputs. Use an owner-only directory. The cache checks
the toolchain, compiler resources, environment, generator sources, stage
inputs and output digests. The exporter still verifies the pack and the
live importer validates the actual draw. An incompatible entry triggers
recompilation. A new shader may still require synchronous work.

`metal_pack.py` and `test_metal_pack.py` accept `--jobs 1` through `--jobs 8`
(default 4). Independent SPIR-V checks, stage translations, library links
and library checks run in bounded batches. Each base stage and library has
one writer per pack. Per-draw reflection and varying checks still run on
every use. Sidecars and the final manifest retain capture order. Use
`--jobs 1` for serial diagnostics. The worker limit does not affect cache
identity. Rebuild `translate_stage` with the matching source before using
the default scalar region translation.

With an artifact cache, the compiler can reuse its precompiled Metal
headers under the same private toolchain and resource identity. If the
compiler rejects the shared cache, the stage is retried with a fresh
module directory. An artifact miss still invokes the compiler. For fully
cold measurements use a new empty directory per run.

### Preparation performance regression

The [unified regression](shader-perf.md) checks 13 retained Animal Well
shader requests and 457 Pathless sparse wave64 fixtures. It measures
cold preparation, persistent restoration and resident hits, then checks
exact GPU readback. The full run requires private inputs. The report
contract tests run without them.
