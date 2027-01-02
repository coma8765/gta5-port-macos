# Shader goldens

The [runner](../../tests/gpu/golden/check.py) rebuilds captured shader
requests through **RDNA → SPIR-V → MSL → Metal** using the
[live exporter](../../tools/anyps5/export_shader_projection.py).
Full captures also run through [ordered Metal replay](../../experiments/gpu/observed_probe.cpp).
See [TESTING.md](../../TESTING.md#golden-shader-regression-tests) for build commands.

## One file per program

The [loader](../../tests/gpu/golden/cases.py) discovers two sets of JSON
files. Each capture references its shaders. Multiple captures can share a
shader without modifying it.

- [shaders/](../../tests/gpu/golden/shaders) contains one file per stage
  and RDNA program. The filename is `<stage>-<first 12 hex digits of the RDNA SHA-256>.json`.
  Each file pins the full RDNA digest and the SPIR-V, optional lowered
  SPIR-V, MSL and binding ABI digests for each translation variant.
  See the [fragment example](../../tests/gpu/golden/shaders/fragment-00950ab3fc25.json)
  and [vertex example with three variants](../../tests/gpu/golden/shaders/vertex-1717ddd01785.json).
- [frames/](../../tests/gpu/golden/frames) contains one file per request,
  named with the first 12 hex digits of the `frame.ps5s` SHA-256.
  A frame identifies each variant by `<shader filename without .json>/<variant name>`.
  A [projected request](../../tests/gpu/golden/frames/a0d6fa1cba98.json)
  contains the sequence, input digest, draw count, order digest and variant
  references. A [full request](../../tests/gpu/golden/frames/dff29c6f4ad9.json)
  adds registration and resource digests, image dimensions, a final RGBA
  digest and draw-written resource digests keyed by writer packet offset.

Only full digests are used for byte comparisons. The loader rejects duplicate
variants, missing references, unused variants and incomplete stage pairs.
The tests discover new files without a separate registration list.

## Private inputs

Set `SHADER_CAPTURES` to an absolute directory outside Git. Store each
request in a subdirectory named after the frame file without `.json`.
The runner also accepts an original request tree with full requests in
`<sequence>/` and projections in `projected/<sequence>/`. The digest directory
takes precedence, so independent captures can reuse the same sequence.

Every request needs `frame.ps5s`. Full requests also need `registration.json`,
the original `ready` marker containing `1` and a newline, and all
`linear-sampled-*.rgba` files listed by the frame. The executable alone
lacks the draw state and resource contents. Changed or missing inputs in a
configured directory fail the test.

Use the [shared shader tools layout](../user_interface/SHADERS.md#shared-shader-tools).
Rebuild `compiler-x86-build/first_draw` and `metal-build/translate_stage`
from the checkout under test when changing the compiler. Follow the
[pinned AnyPS5](../../tools/anyps5/README.md) and
[SPIRV-Cross](../../tools/anyps5/metal/compile-modules.md) setup guides.
Install the SPIR-V tools and Apple Metal toolchain. If the Metal tools are
installed elsewhere, export `METAL_BIN_DIR` with their absolute directory.

## Testing one shader

Pass the shader filename without `.json` to `--shader`. The filter runs
every matching capture in the selected mode and keeps **all** its draws,
bindings and readbacks. A filter with no matching captures fails.

```sh
export SHADER_CAPTURES
python3 -B tests/gpu/golden/check.py --tools "$TOOL_ROOT" \
  --shader fragment-268cb6dd8d39 --projected
python3 -B tests/gpu/golden/check.py --tools "$TOOL_ROOT" \
  --shader fragment-00950ab3fc25 \
  --renderer build-goldens/experiments/gpu/gpu_observed_metal
```

## Adding a shader

1. Establish a reference with a known-good compiler and a recorded request.
   Reuse the existing program file if its stage and RDNA digest match.
   Put additional translation variants in that file. A variant name is a
   stable label within its program, such as `base` or `lowered-8ddb2ef69287`.
2. Add the frame file with the exact input digests and variant references.
   The order digest is SHA-256 over compact JSON in draw order. Each row
   contains the packet word offset, first vertex and vertex count, followed
   by the vertex and fragment [variant fields](../../tests/gpu/golden/cases.py)
   and each stage's reflection digest. Use an empty string for absent lowered
   SPIR-V in the order digest. The shader file omits that field.
3. For full submissions, verify the GPU completion, hash the final RGBA bytes
   and record every draw-written resource by its last writer. Exclude fill-only
   resources. Keep the underlying inputs, compiled products and readbacks private.
4. Run the public manifest tests, the focused check above and the
   [complete suite](../../TESTING.md#golden-shader-regression-tests).
   Review the first changed compiler stage and downstream outputs before
   accepting reference changes. The tests never update expected results.

## What the checks prove

| CTest name | Current verified coverage |
| --- | --- |
| `gpu.golden.manifest` | File discovery, input isolation and rejection of invalid references, changed stages, draw order and readback bytes |
| `gpu.golden.translation` | 16 projected draw pairs compiled and linked across two requests, with no GPU execution |
| `gpu.golden.metal` | 284 ordered draws executed across three full submissions, three RGBA buffers and 60 draw-written resources compared |

Each private test starts with an empty artifact cache. It copies only pinned
inputs and the ready marker. The exporter rebuilds SPIR-V, translates through
SPIRV-Cross, compiles and links Metal libraries and regenerates any storage
proof. Only work produced in the same invocation can be reused.

Replay checks the GPU receipt against the input capture, registration and
fresh frame manifest. It hashes the returned bytes independently. The three
initial final images are opaque black, so the suite also checks textures
with varying pixels. These are offscreen checks with no presentation or
gameplay verification.

The initial references used retained output from a separate run and a replay
of its saved libraries at `7d6389bf`. Fresh compilation reproduced all
36 variants of 34 distinct programs. Of those programs, 29 were exercised
in full Metal replays and five more reached library linking.
