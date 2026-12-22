# Offline AnyPS5 draw bridge

Use this probe with **trusted local compiler output** and a generated draw
whose inputs you have checked. The CLI executes real Metal commands. It
does not sandbox arbitrary SPIR-V or infer correct resources from a filename.
Use private directories outside the repository for all shader data.

## Prepare

Follow the [archive compiler](../archive-spirv.md) and
[Metal build](compile-modules.md) instructions to configure the two
toolchains. Use a new output directory. The SPIR-V generator is separate
from the native Apple silicon process. It needs no guest runtime.

```sh
umask 077
cmake --build "$PRIVATE/metal-build" --parallel
ctest --test-dir "$PRIVATE/metal-build" --output-on-failure
mkdir "$PRIVATE/invocations"
d="$PRIVATE/invocations"
"$PRIVATE/spirv-build/archive_spirv" --invocation "$d" "$PRIVATE/graphics/"*.bin
for f in "$d/"*.spv; do spirv-val --target-env vulkan1.1 "$f" || exit 1; done
draw="$PRIVATE/metal-build/execute_draw"
"$draw" --plans "$d/"*.spv > "$PRIVATE/plans.log"
```

The plan scan continues through rejected records and exits 1 if any fail.
It checks the stage profile and reflects the resource layout after MSL
translation. It does not link pairs or submit GPU work. Use compile_modules
separately to check Metal library creation for the whole inventory.

The compiler preserves the diagnostic defaults in archive-spirv.md.
`--invocation` selects identity RGBA routing and saves the compiler's
push data in a sibling .push file. A used push block spans the declared
128 bytes. Only the unused tail is padded. Oversized runtime data uses
a .data file containing the exact ShaderData words. Keep each module and
its sidecars from the same invocation. Never substitute a guessed block.
For shaders expecting pixel XY in v2:v3, pass `--invocation --position-xy`
to select 0x302. The default 0x2 expects perspective center only. These
profiles specialize zero user words, so any dependence on real user values
must be reviewed before interpreting pixels. See the [wave probe](wave-probe.md)
for the separate diagnostic wave override.

## Run

For an isolated replay build, configure from the repository root.

```sh
cmake -S . -B "$PRIVATE/replay-build" -DPS5_CPU=OFF -DPS5_ARCHIVE_SPIRV=ON \
  -DSPIRV_CROSS_ROOT="$SPIRV_CROSS_ROOT" -DSPIRV_CROSS_BUILD="$SPIRV_CROSS_BUILD"
cmake --build "$PRIVATE/replay-build" --target gpu_replay --parallel
replay="$PRIVATE/replay-build/experiments/gpu/gpu_replay"
"$replay" --probe-spirv "$vs" "$ps" "$resources" > "$PRIVATE/result.rgba32f"
```

The standalone equivalent is `execute_draw VERTEX.spv FRAGMENT.spv DIRECTORY`.
The directory supplies files named vertex.buffer.N, fragment.buffer.N,
vertex.texture.N or fragment.texture.N for the indices in the plan.
These are **final Metal slots**. The compiler can order resources by first
use, independently of the order of SGPRs or Vulkan binding numbers. The
caller must verify the bindings against the shader and its descriptor plan.
Each buffer is a little-endian array of 32-bit words with the exact logical
extent. Textures use tightly packed RGBA8Unorm. A 2D input is 8 by 8,
an array has eight slices, and a volume has eight Z planes. Planes are
stored in increasing order. Multisample inputs use one full plane per
sample, in index order. A per-sample Metal pass transfers the supplied
values to a shared multisample texture. Two, four or eight planes must be
supported by the device and cover every static sample index. For dynamic
selectors the CLI recognizes two forms. A slot marked `[map=N]` takes
64 packed little-endian R32Float words. Bit k of N selects nibble k.
The loader rejects noncanonical words and checks every used nibble against
the sample count. For a recognized depth loop, `count_word=N` identifies
the push word containing log2(samples) in bits 16 through 19. Otherwise
only the API can supply an independently proven exclusive bound in
`Bindings.verified_sample_limit`. Leave it zero for unknown selectors.

For fixed sample fetches on devices without 8x support, use an empty
directory and run the following with SPIR-V Tools on PATH.

```sh
python3 tools/anyps5/metal/sample_layers.py "$PRIVATE/layers" "$d/fragment.spv"
```

Run the resulting module with eight RGBA8 planes in sample order. The
converter validates both modules and preserves the compiler sidecars.
It changes integer (x,y,sample) fetches to (x,y,layer) at mip zero.
Filtered reads, dynamic indices and image queries are excluded. This
does not simulate multisample rasterization.

The diagnostic uses normalized nearest clamp
and one mip. Other sampler states require explicit bindings in the API.

The probe submits a single non-indexed triangle with IDs 0, 1, 2. By default each
color attachment starts transparent. With `--clear-sentinel` it starts at
RGBA (0.25, 0.5, 0.75, 1). Output is one 1024-byte row-major
8 by 8 RGBA32Float plane per target in increasing MRT order. Depth follows all color planes as 64
little-endian Depth32Float values, cleared to one with comparison always.
The private depth attachment transfers once to a shared buffer. A single
write-only float 2D image produces one zero-cleared RGBA32Float plane.
Check the shader writes unique in-range coordinates before submitting.
Reflection requires FragCoord but cannot prove that mapping. No guest
writeback or presentation occurs. Exit 77 means no Metal device.

## Reproduce genuine RDNA checks

The following inputs identify archive allocations. Draw state, test
textures and pairings are generated. The triangle exports UV from the
vertex ID. The first check changes scalar colors and uses two patterned
textures to verify normalized coordinates and inverse alpha. The second
checks all attachments for one through eight float4 load programs.

```sh
testdir=tools/anyps5/metal
python3 "$testdir/check_triangle.py" "$draw" "$d/primitive-104858.spv" \
  "$d/pixel-381126.spv" "$d/pixel-409827.spv" "$d/pixel-2473372.spv"
python3 "$testdir/check_targets.py" "$draw" "$d/primitive-104858.spv" \
  "$d/pixel-381126.spv" "$d/pixel-2840062.spv" "$d/pixel-2841721.spv" \
  "$d/pixel-2842601.spv" "$d/pixel-2842136.spv" "$d/pixel-2844375.spv" \
  "$d/pixel-2840432.spv" "$d/pixel-2843026.spv"
```

## In-process API

Include draw_bridge.hpp in an ARC Objective-C++20 translation unit linked
with the pinned cross_msl target, Metal and Foundation. Pass validated
SPIR-V words to bridge::prepare(device, words, vertex). Inspect Stage.plan,
populate bridge::Bindings for each stage, then call
bridge::execute(device, vs, vertexBindings, ps, fragmentBindings).
For depth, storage images or flat color data, use `bridge::execute_pixels`
with the same arguments. It returns a vector of floats in CLI plane order.
The caller owns already resolved resources through the synchronous return.
Buffers are shared, zero-offset Metal views. The encoder uses them directly
and supplies logical lengths in the reserved size table. Dynamic loads
still require trusted bounds-checked code. For immutable shader_data the
probe checks constant word accesses against the supplied byte extent.
Keep all inputs immutable throughout execution, including across stages.

The default draw rejects unresolved physical addresses, vertex fetches,
unsupported layouts and unproven wave behavior. Narrow exceptions cover
uniform ballot tests and a checked fragment kill. Separate opt-in probes
support [sparse fragment quads](wave-quad.md), [dense fragment wave64](dense_fragment.md)
and [wave64 vertex capture](wave-dispatch.md)
with [checked physical reads](physical-reads.md). A matching readback
covers only the supplied state and compared outputs.

### Reusing an immutable Metal draw

Keep one `bridge::DrawCache` on the replay owner for each Metal device.
Its optional second and third constructor arguments are the read and
capture paths for Metal binary archives. A lookup compares both complete
SPIR-V modules, the sparse wave base and reference mode. New pairs can reuse an existing vertex or fragment function. The cache
retains at most 32 pairs and 32 MiB of SPIR-V keys. Eviction releases the cache's
reference while existing handles stay valid.

```cpp
bridge::DrawCache cache(device);
auto pair = cache.get(vertexWords, fragmentWords, quadBase);
auto pixels = bridge::execute_pixels(device, pair->vertex, vertexBindings,
                                     pair->fragment, fragmentBindings, false, pair.get());
```

Reuse the cache between submissions. Resolve the current resources against
each stage's plan and keep them alive for the draw. Every execution validates
the bindings, even when the immutable pipeline is already prepared.

Use `execute_draw --wave-quad 0 --measure-preparation vertex.spv fragment.spv resources`
for a sparse probe. Standard error reports the first in-process translation,
reflection, Metal library and render pipeline preparation, then median and
p95 over 21 repeat lookups. File loading, resource creation and GPU execution
are outside this timer. The driver may already have compiled code cached.
The command writes the normal draw readback to standard output.
