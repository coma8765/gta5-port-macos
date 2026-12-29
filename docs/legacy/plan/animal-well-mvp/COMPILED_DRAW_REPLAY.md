# Compiled first-draw replay

`gpu_observed_metal` accepts a separately compiled pair at the same offline
replay entry point:

```sh
gpu_observed_metal --submission capture.ps5s --first-draw \
  --compiled-draw vertex.spv vertex.json fragment.spv fragment.json \
  --metal-pipeline draw.metallib translation.json
```

Use the compiler's version 2 stage JSON. Each stage declares `stage`,
`entry_point`, `capture_sha256`, `spirv_sha256`, `spirv_words`, `guest_entry`,
and `draw` with `queue`, `sequence`, `packet_word_offset`, `first_vertex`
and `vertex_count`. The reader joins both stages to the first reduced draw
and checks the registered shader entries. Runtime data uses
`runtime_abi_version`, `bda_abi_version`, `bindings`, `specialization`,
`push_constant_offset_bytes`, `push_constants` and `vertex_attributes`.
Push constant offsets and buffer extents are in bytes. Binding kinds and
roles use the producer's numeric ABI. Module checking covers the SPIR-V
header, instruction framing and single matching stage entry. Validate the
modules with the producer's SPIR-V validator before translation.

The translation manifest has `version: 1`, `binding_layout: "discrete"`,
and lowercase SHA-256 strings in `metallib_sha256`,
`vertex_spirv_sha256` and `fragment_spirv_sha256`. It records which trusted
translation produced the library. Hash checking detects substituted files.
The library exports `vertex_main` and `fragment_main`. This bridge supports
the discrete Metal layout with a push block at buffer 0, storage elements at
buffers 1 and 2, and the size table at buffer 25. Vertex data uses buffer 3.
The Fragment stage uses texture 0 and sampler 0. Physical addresses and
nonempty specialization are explicitly unsupported.

`--metal-pipeline` stops after creating the Metal pipeline from the genuine
attachment and vertex layout. Use `--metal-readback` in its place to require
bounded captured storage, encode the verified fills and first draw, wait for
GPU completion, and emit tightly packed RGBA pixels to stdout. Diagnostics
and visibility go to stderr. The output belongs to the first draw's color
attachment. Presentation and a full frame require the later draw and flip
path. Keep all private captures and shader artifacts outside the repository.

## Ordered frame

Use the compiler's ordered `frame.json` and the separate, privately verified
registration record:

```sh
gpu_observed_metal --submission capture.ps5s --ordered-frame frame.json \
  --registration registration.json
```

For live full-frame readback, pass the JSON report from `ps5_live`
`--capture-submission`, or its extracted `submission_registration` object.
Replay checks the saved capture digest, queue, sequence, submit PC and
command buffer identity, then checks the slot order and flip packet. The
receipt's attachment draw must match the final writer of the registered
surface before execution. A verified receipt is reported as
`registration_receipt=verified`. Legacy registration records containing
only the capture digest and surface fields remain usable for diagnostics
and generated fixtures. The supported live
registration is RGBA8 UNORM and readback is tightly packed, with
`row_bytes = width * 4`. At 3840 × 2160 that is 15,360 bytes per row and
33,177,600 output bytes. The guest tiled allocation instead occupies
33,423,360 bytes, including 128 × 128 tile padding. Readback omits guest
tile padding. Treat the registration record as trusted capture evidence.

The ordered export uses `version: 1`, `capture_sha256`, `queue`, `sequence`,
and `draws` in one-based ordinal order. Each draw includes the packet offset,
first vertex and vertex count. Its `vertex` and `fragment` objects contain
`module`, `module_sha256`, and `reflection`. `metal_translation_manifest`
names the translation JSON for that pair. Paths are relative to their
manifest. The Metal translation JSON uses the discrete binding contract
above and adds `metallib` relative to that JSON.

`--ordered-plan` uses the same inputs and checks the ordered fill program
and dimensions, the capture-bound shader pair, storage ownership, sampled
writers, target loads, and flip surface. It skips Metal translation loading
and emits no pixels. Unsupported compiled resource layouts and
fixed-function states fail explicitly. The synthetic regression can select
`renderer: "generated_profiles"` to exercise ordered passes and flip
selection using the built-in profile shaders. That mode requires a
generated capture.

Use `--ordered-prefix frame.json --registration registration.json N` for a
diagnostic run of the first `N` compiled draws. It reports GPU completion
and the last executed packet, and never emits pixels, even when `N` equals
the frame draw count. The full-frame command still requires all draws and
the selected flip writer. The compiled encoder currently supports zero,
one, or two reflected Fragment storage buffers and up to six sampled
images sharing the supported sampler. An explicitly unbound image uses
a zero texture.

An ordered replay or prefix can use `--metal-pack pack.json` from the Metal
exporter. It must match the exact capture and the ordered compiler manifest.
Replay checks the pack's per-draw translation manifest and library hashes,
the stage request and SPIR-V identities, reflection hashes, and the discrete
Metal resource indices it supports. A pack row without a validated linked
library stops replay at that draw.

For compiled sampling, the supported normalized single-level descriptors
are nearest/clamp and linear/repeat, as decoded by the pinned AnyPS5
`GuestSamplerResource.cpp`. The compiled adapter classifies null sampled
descriptors using `GuestTextureResource.cpp` and supplies the transparent
black 2D texture semantics from `PlaceholderImages.cpp`. It rejects null
image operations that require size, comparison, fetch, gather, or other
image behavior outside ordinary color sampling.


A draw with an unbounded reflected storage read requires a capture-specific
`--storage-proof proof.json`. Replay verifies the capture, manifest, draw,
module, reflection, and descriptor identities, then rechecks the SPIR-V
bounds guards. The verified extent must equal the Metal buffer length and
its shader-visible size-table entry. Run `--validate-storage-proof` with the
same manifest and registration to check the proof without submitting draws.
