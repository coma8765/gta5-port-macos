# First draw compiler bridge

This optional offline tool reduces a real PS5S submission, selects its first draw,
resolves Main/Vertex and Fragment programs, decodes captured vertex descriptors,
and invokes the pinned AnyPS5 recompiler with bounded request memory.
It uses the existing two-descriptor generic vertex range policy and fails closed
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

The compiler slice must provide `libshader_recompiler_private.a` and the glslang
SPIRV and glslang static libraries. CMake also links `liblibc.dylib` when present.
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

In an Automatic window, `--shader-library "$PREPARED_INDEX"` alone selects
the prepared library and disables automatic compiler discovery. A missing
shader then stops the run. To allow fresh exports, pass a new request
directory and a trusted exporter as in the [comparison procedure](../shader_report.md).
The runtime reproduces exact keys from each captured submission. Only packs
matching the selected toolchain can supply compatible ranges, subject to
the same translation and range checks as a fresh export. Other toolchains
remain exact-only. The renderer still creates Metal pipeline states on
demand. With an exporter configured, a missing draw can trigger a fresh
export. With preparation disabled, lookup stays exact.

### Admitting and restoring live shaders

1. Keep the [queue session](../../experiments/live/shader_queue.md), immutable
   capture and draws reduced from that capture together. Automatic passes
   the trusted worker's `toolchain_sha256` future to `WindowShaderStore::preload`.
   Store candidates must match it even on a foreground restore. Prepared
   indexes retain their own pins, including mixed-toolchain indexes. Only a missing
   `index.json` permits `Bootstrap::on_demand` to start empty. Leave a
   malformed or stale prepared library in place and report the error.
2. On a cache miss try `WindowShaderStore::restore`. If it rejects the
   candidate, use the optional reason to diagnose the miss and request
   fresh work. Retain the exact bytes sent to the worker, including any
   `project_shaders` selection. Import with `import_realtime_shader_artifacts`
   using those bytes and the expected toolchain. The importer checks
   capture, producer revision, pack and sidecar identities, stage requests,
   module and library hashes, entry points, ABI, layouts and resources.
   Unsupported specialization or a mismatched storage proof rejects the pack.
3. Before publishing, match the complete result to the requested ordinals.
   Call `validate_compiled_draw` for every original packet and compare its
   `realtime_shader_key` with the imported key. `WindowShaderStore::stage`
   checks the full request or its exact projection against the same pack.
   After successful replay and completion validation, use
   `queue.publish(owner, ...)` to guard `RealtimeShaderCache::remember`,
   `WindowShaderStore::publish` and promotion of the staged Metal cache.
   Keep all linked files alive.
4. Call `Frame::bind_for_replay` with each current draw, including after
   restore. The v2 key covers registered programs, user words, tables,
   shader context and draw range. Mutable vertex and buffer contents come
   from the current capture. Only verified range-independent or triangle
   basis translations can share ranges. Relocation also requires the
   supported fetch and unchanged table bytes. A saved alias names one
   exact target and its original pack. Storage proofs never supply aliases.
   Each use rechecks the live descriptor, guarded access and exact extent.
   Replay still checks fills, ordered writes and texture backing.

The private store binds each pack to the Metal device, OS and replay ABI
with a `host-<pack digest>` file. Missing or mismatched pins cause a miss.

### Seed a private store from completed requests

Use [the seeding script](seed_window_store.py) with trusted full exports
on the current host. Set `PREPARED_INDEX` to the directory containing
`index.json` and `REQUESTS` to a retained session's request directory.
Choose a new absolute `SHADER_STORE` path under a private directory you
own. Run from the repository root with a [Release build](../../README.md#build-and-test).

```sh
cmake --build build --target realtime_shader_keys
python3 -B tools/anyps5/seed_window_store.py \
  --keys build/experiments/gpu/realtime_shader_keys \
  --index "$PREPARED_INDEX" --requests "$REQUESTS" --store "$SHADER_STORE"
```

The script scans numbered request directories containing `frame.ps5s`,
`pack/pack.json` and `export/frame.json`. It skips keys already in the
prepared index and writes entries referencing the original directories.
Keep the exports and their workspaces in place. Use `--shader-store "$SHADER_STORE"`
with the explicit exporter on a later launch. The renderer validates each
candidate again. The prepared index stays unchanged.

### Generated cache tests

Run the generated tests on macOS without game files or a compiler worker.

```sh
cmake -S . -B build-cache -DPS5_CPU=OFF -DCMAKE_BUILD_TYPE=Release
cmake --build build-cache --target gpu_realtime_shader_cache_test window_shader_store_test
ctest --test-dir build-cache -R '^(gpu[.]realtime[.]shader_cache|live[.]window[.]shader_store)$' -V
```

The store test compares a synthetic output digest from the bound library
and current vertex bytes across a process restart. A cold draw needs two
simulated stages, one link and one pipeline. Restoring it creates one
process-local pipeline with zero compiles or links. A color change reuses
the binding and changes the digest. A new fragment needs one additional
stage, link and pipeline in the original process.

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

### Live compiler requests

The launcher creates a private `$ROOT/exporter` for one session. Link or
install `compiler-x86-build/first_draw`, `metal-build/translate_stage` and
`spirv-tools-build/tools/{spirv-val,spirv-as,spirv-dis}` there from a trusted
toolchain. Set `METAL_BIN_DIR` to the absolute directory containing `metal`,
`metallib`, `metal-nm` and `air-validate`. The bundled alternative is
`apple-toolchain/mounted/Metal.xctoolchain/usr/metal/current/bin` under the
exporter, with `32023/bin` as the fallback. Keep the compiler resources
installed alongside Metal.

Launch with one end of a full-duplex Unix socket as stdin.

```sh
python3 -E -s -B tools/anyps5/live_export_worker.py "$ROOT/exporter"
```

The worker first reports `RT_EXPORT_IDENTITY toolchain_sha256=...` on stderr
so the renderer can verify warm hits while the standard headers compile.
`RT_EXPORT_SETUP elapsed_us=...` then signals readiness for compilation.
Install the worker and its modules from the same revision as the launcher.
Set `PS5_WINDOW_SHADER_JOBS` to an integer from 1 to 8 (default 8) to limit
concurrent compiler work. Send one request at a time
on the socket. Each line contains the type, decimal sequence and newline.
Both types use an immutable live-origin PS5S with the requested sequence.

| Request | Directory | Launcher inputs |
| --- | --- | --- |
| `P12\n` | `$ROOT/projected/12` | The reduced `frame.ps5s` with the selected draw packets, program metadata and required binding resources. Omit the full registration and proof. |
| `F12\n` | `$ROOT/12` | The original `frame.ps5s`, its matched `registration.json`, then a `ready` file containing `1\n`. |

The version 1 or 2 receipt must match the SHA-256 of the capture, queue,
sequence, submit PC, command address and word count. The worker runs
`first_draw --frame` for each request. It validates the ordered export,
SPIR-V, reflection, bindings and Metal pack even when it reuses stages or
linked libraries. It needs no reference frame, prebuilt pack or helper scripts.

Read a single byte from the socket. A `Y` publishes `export/frame.json` and
`pack/pack.json` under the request directory, with the pack moved into place
last. A full request may also publish `draw70-storage-proof.json`, the
existing importer filename for one proof bound to the actual packet.
On `N`, see `shader-export.log` in the request directory. Retry a declined
projection with `F` and the same sequence in the full request directory.
An omitted input or a required storage proof always needs the full capture.
The renderer must still validate the returned artifacts against its live draws.

The default cache is `$ROOT/exporter/artifact-cache`. To share an owner-only
cache, write three absolute paths on separate lines in the exporter's
`metal-cache.conf`. They are the tools directory (retained for compatibility),
cache directory and session root. With this configuration the worker reads
shared hits and stages writes in `$ROOT/exporter/pending`. The launcher moves
verified records into the shared cache after successful replay. The next
request discards uncommitted records. The worker imports its own adjacent Python
modules. Tool or resource changes trigger fresh compiler identification and
header setup. Restart the worker after changing the SDK, environment or Python
sources. Retain published request directories for as long as the store uses them.

Run the portable socket tests or exercise the real toolchain with generated
draws in a fresh workspace. The latter checks repeated pairs, a changed
descriptor, fallback on omitted vertex data and comparison with a fresh compiler.

```sh
python3 -B tools/anyps5/test_export_shader_projection.py
python3 -B tools/anyps5/test_frame_export.py --worker "$TOOL_ROOT"
```

### Verified compiler worker

A long-lived Python exporter can keep the toolchain ready while accepting
new shader requests. Use absolute `Path` objects and a private workspace.

```python
from metal_pack import MetalCompiler

compiler = MetalCompiler(translate_stage, spirv_bin, metal_bin, jobs=8)
compiler.prepare_headers(private_workspace / "headers")
# For each new export, choose a fresh output directory.
hits, misses = compiler.build_verified(capture, frame_json, output, artifact_cache)
```

The optional setup compiles only Metal's standard library and SIMD headers.
It reads no game or shader inputs. Keep the new header directory alive while
the worker is running and discard it on shutdown. Start a new worker when
the toolchain, SDK, generator sources or environment change. Each request
still validates SPIR-V, checks reflection, generates missing artifacts,
links the required pairs and verifies the pack, symbols and AIR. The caller
can publish the output only after a successful return. Discard partial
output on failure. Run with Python assertions enabled.

Omit `prepare_headers` for a one-shot request. This avoids building a
reusable module cache. The CLI offers the same option with `--single-use`
and can run pack verification before returning with `--verify`. The latter
looks for `metal-nm` and `air-validate` alongside `metal`. These options
preserve the normal pack format. Default CLI compilation still uses the
module cache. The three compiler modes have separate artifact namespaces.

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

## Independent indexed draws

Use `first_draw --indexed-pair CAPTURE.ps5s ORDINAL NEW_DIRECTORY` for a single
zero-based draw in the command segment of a live PS5S file. The common plan and
register reducer must agree on every draw offset. Dispatches preserve their
place in the plan and do not consume draw ordinals. This offline path supports
independent non-mesh passes and does not execute queue effects.

Rebuild both `first_draw` and `translate_stage` for indexed export. The vertex
request uses the recorded guest wave width so a wave64 ballot keeps both words.
On both wave sizes, the pinned compiler synthesizes the vertex and primitive
counts in `s3` from the wave width. Before constant folding, the exporter
requires the incoming `s2` to be dead. The low byte of `s3` may form a vertex
mask for self-bit tests and intersections with matching ballot words. The
high byte counts primitives. Its mask may only guard a primitive export
that the vertex backend ignores. Any other live use fails export.
After validation, `indexed_pack.py` selects `indexed-vertex` mode. It replaces
a read of the invocation's own ballot bit with the original predicate in memory.
A wave-wide skip can become a local branch only when the skipped region has
no side effects and every inactive result equals its bypass value. Other lane
reads, barriers and cross-lane operations fail translation. The original SPIR-V stays
intact. The resulting `vertex_main` uses the regular raster ABI.

To validate and export every pair into a fresh private directory, run

```sh
python3 tools/anyps5/indexed_pack.py CAPTURE.ps5s NEW_DIRECTORY \
  --sha256 "$CAPTURE_SHA256" --first-draw "$FIRST_DRAW" \
  --spirv-val "$SPIRV_VAL" --translate-stage "$TRANSLATE_STAGE"
```

Each `pairN/manifest.json` records the SHA-256 of eight local files, covering
SPIR-V, version 2 reflection, MSL and Metal ABI for both stages. The draw records
include the command segment address, ordinal, packet offset and effective
vertex range. Fragment `color_exports` records the original shader mask, target
mask and export formats. The exporter verifies all declared float4 outputs,
including masked outputs. Consumers must authenticate the pack against the
current submission, revalidate bindings and attachments, and apply the current
write masks. A manifest alone cannot authorize rendering. Unproved auxiliary
buffers and array images remain unsupported. Keep all artifacts private.

Configure this directory with `INDEXED_TRANSLATE_STAGE` and `INDEXED_SPIRV_VAL`
set to the corresponding executable paths to include end-to-end Metal pack
validation in `ctest -R indexed.compile`. The test generates its own inputs.

### Live indexed draws

A windowed Automatic launch uses the validated window installation for
`first_draw`, `spirv-val` and `translate_stage`. The build selects Python and
`indexed_pack.py`. Other launch modes retain the explicit configuration.
Set all three absolute paths in `PS5_INDEXED_FIRST_DRAW`,
`PS5_INDEXED_SPIRV_VAL` and `PS5_INDEXED_TRANSLATE_STAGE` to override the
installation. A partial override cannot compile a draw. Use only trusted
local tools because the compiler receives private capture data.

Automatic stores successful stage translations in the private
`.window-shader-store/indexed` directory. The key covers SPIR-V content,
translation mode and flags, exporter source, translator and validator
binaries, and the pinned SPIRV-Cross revision. A new job still exports the
current draw and validates its SPIR-V. It may reuse only MSL and reflection
data. It checks bindings, interfaces and exports again before sealing a new
manifest. `INDEXED_TRANSLATIONS` counts persistent stage hits and misses per
job, separately from ordinary `RT_SHADER_LOOKUP` events and in-job hits.
Explicit indexed overrides use no persistent store.

Independent draws share one compiler job per submission. For a split
graphics barrier, the host supplies the joined PS5S and the original 14-word
jump via `--terminal LINK --terminal-sha256 DIGEST`. The exporter checks
that digest and passes the same private copy to every `first_draw --indexed-tail`
invocation. Draw offsets refer to the joined stream. Scratch addresses must
belong to the physical segment containing the NOP.

The graphics queue checks the exact preceding serial and command segments
before starting the job. The importer checks each manifest against the
digest returned on the private pipe. The temporary pack is removed after
synchronous staging.
A missing context after checkpoint restore, unresolved child or unsupported
queue history blocks this route until a successful graphics suspend. A
compiler, import or Metal error aborts publication without a renderer retry.

A mixed submission with a pre-wait indexed prefix requires a rebuilt
`first_draw` supporting `--indexed-window` and an indexed-capable
`translate_stage`. A verified tiled BGRA8 store and global acquire must
precede the contiguous retained draws. Only uncompressed SW_64KB_R_X
attachments without auxiliary planes are accepted. One private exporter handles up to
256 consecutive projections. Each draw keeps its global ordinal across batches.
The ICW1 context carries that ordinal, the packet offset, the inventory
digest and the ordered CX, SH and UC register banks. The IPW1 pipe reply
pins both the projected PS5S and ICW1 digests, ordinal, offset and manifest.
Independent packs continue to require IPN1.

Only declared direct read-only buffers and verified Standard64KB BGRA
samples with the checked sampler may accompany supported vertex fetches.
The renderer shares identical Metal functions within one submission.
The exporter still invokes `first_draw` on each projected draw. Only exact
matches of the stage and complete SPIR-V bytes can reuse validation and
Metal translation inside that job. The 4 MiB cache holds binary, source
and ABI bytes. A miss or full cache runs the tools normally. Each draw
rechecks reflection against its own metadata and gets a new manifest.

The exporter flushes each IPW1 receipt before waiting for the next pair
of input digests on a private socket. The host imports that result before
replacing either input. Final EOF and a successful exit are required before
Metal replay. Cancellation or a failed receipt discards the entire submission.
Rendering stages
a single replacement in the ordered journal. The display suffix and final
commit remain responsible for presentation and publication.

For a generated cross-build check with those variables set, run
`indexed_stage_request_test --write-window FRAME CONTEXT` in a private
scratch directory and pass both paths to
`scoped_indexed_draw_test --compiled-window FRAME CONTEXT`. This exercises
global ordinals 255 and 256 through one real compiler job and importer.

To test the Automatic paths, unset the three overrides and run
`scoped_indexed_draw_test --compiled-window FRAME CONTEXT TOOL_ROOT PRIVATE_STORE`
twice with absolute paths and an initially empty private store.

With the explicit tools, run `scoped_indexed_draw_test --display` on a unified
memory Metal device. The generated fixture registers both guest stages,
selects two indexed draws after the render wait, and checks the committed
BGRA pixel and completion. The `translated_display_draws` audit count
advances only after ordered Metal execution and journal commit. A shared
flip alone does not establish translated execution.

Display windows use the same global ordinal and per-draw receipt as the
prefix. They also admit verified 1×1 RGBA8 and tiled BGRA8 sRGB mip chains
with their matching samplers. Uniform CMASK selects load or transparent
clear. An unresolved mask fails because a translated draw has no proven
opaque coverage. Pre-metadata primitives retain the legacy path. Once a
declared layout selects compilation, an invalid stage aborts the submission.

For final acceptance, rebuild the scoped runner and `first_draw` from the
same revision and rebuild `translate_stage` from `tools/anyps5/metal`.
Configure the runner against that checkout so its CMake-selected Python
and `indexed_pack.py` stay available. Verify the generated cross-build
check above with the intended binaries first.

`tools/session_matrix.py` removes inherited `PS5_*` settings. Pass the
trusted absolute paths explicitly with `--indexed-first-draw`,
`--indexed-spirv-val` and `--indexed-translate-stage`. A shader library
or general shader exporter alone cannot enable this compiler.

Start with fresh queue history. Graphics queue 1 must carry consecutive
nonzero serials from the verified initial context or a successful graphics
suspend. A loaded checkpoint alone cannot establish inherited CX. A
diagnostic PS5S omitting register tables or shader resources cannot
establish rejection or acceptance of the original live inventory.
