# Animal Well shader goldens

These tests use captured Animal Well draw requests and the same
[live exporter](../../tools/anyps5/export_shader_projection.py) as the
window compiler. The [runner](../../tests/gpu/golden/check.py) rebuilds
RDNA → SPIR-V → MSL → Metal from the captured bytes. The replay test
then submits the ordered draws to [Metal](../../experiments/gpu/observed_probe.cpp)
and reads back the results. See [build and run commands](../../TESTING.md#golden-shader-regression-tests).

## Coverage

| CTest name | Inputs | Checked result |
| --- | --- | --- |
| `gpu.golden.aw.manifest` | Public digests | Inventory, input isolation and rejection of corrupted stages, draw order and readbacks |
| `gpu.golden.aw.translation` | Projected requests 7711 and 7713 | 6 + 10 draw pairs compiled and linked, no GPU execution |
| `gpu.golden.aw.metal` | Full requests 1, 41 and 6511 | 94 + 95 + 95 ordered draws executed, three final RGBA buffers and 60 draw-written resources compared |

The full replays cover one vertex program and 28 fragment programs.
The projected requests share seven of these and add five fragment programs.
Together they cover **34 distinct RDNA programs and 36 translation variants**.
The larger executable inventory contains 102 programs. The remaining
27 graphics and 41 compute programs lack matching requests in this suite.
An inventory or diagnostic result alone cannot establish execution coverage.

All three final 3840 × 2160 buffers are opaque black for these submissions.
The runner also checks 20 intermediate and final draw-written resources
per submission, including textures with varying pixels. Each check identifies
the last writer by its packet word offset. Fill-only resources are excluded.
This measures offscreen replay. It provides no evidence of presentation or
interactive gameplay.

## Private inputs

Keep the original shader request tree outside Git. Set `AW_CAPTURES` to
the absolute path containing these files from the reference run.

```text
{1,41,6511}/frame.ps5s
{1,41,6511}/registration.json
{1,41,6511}/linear-sampled-0.rgba
{1,41,6511}/ready
projected/{7711,7713}/frame.ps5s
```

The input digests in [frames.json](../../tests/gpu/golden/frames.json)
identify the exact captures, receipts and sampled textures. Each full
request needs the original ready marker (`1` followed by a newline).
An executable alone lacks the register state, draw order and resource
contents. A different run with matching sequence numbers can have different
inputs. An explicitly configured path with missing or changed inputs fails.

Use the [shared tools layout](../user_interface/SHADERS.md#shared-shader-tools).
Rebuild `compiler-x86-build/first_draw` and `metal-build/translate_stage`
from the checkout under test when changing the compiler. Follow the
[pinned AnyPS5](../../tools/anyps5/README.md) and
[SPIRV-Cross](../../tools/anyps5/metal/compile-modules.md) setup guides.
Install the SPIR-V tools and Apple Metal toolchain. If the Metal tools are
installed elsewhere, export `METAL_BIN_DIR` with their absolute directory.
The two private tests require the compiler tools. Only the full replay needs
access to a Metal device.

## What a mismatch means

1. Each test starts in a temporary workspace with an empty artifact cache.
   It copies only the pinned inputs and ready marker. It ignores saved
   exports, libraries, proofs and readbacks. Repeated stages may reuse work
   produced within the same invocation.
2. `first_draw --frame` resolves the actual guest entries and emits SPIR-V
   with shader caching disabled. The [Metal pack builder](../../tools/anyps5/metal_pack.py)
   validates the modules, translates through SPIRV-Cross, compiles and links
   with Apple's tools, and verifies the resulting artifacts. The exporter
   regenerates the storage proof when required.
3. [aw.csv](../../tests/gpu/golden/aw.csv) pins SHA-256 digests for each
   stage's RDNA bytes, generated SPIR-V, optional lowered SPIR-V, MSL and
   binding ABI. The per-request order digest covers the packet offsets,
   vertex ranges, both stage variants and reflection in draw order. A missing
   translation, changed variant or reordered draw fails even if the pixels match.
4. Full replay must return a GPU completion tied to the capture, registration
   and newly generated frame manifest. The final RGBA bytes and each draw
   resource must match their independent reference digests. The runner
   rejects missing or duplicate writers and rehashes the actual readback files.

## Reviewing new expectations

The initial reference used the retained compiler output of a separate AW run
and an offscreen replay of those saved libraries at `7d6389bf`. A fresh
compile from the five original requests reproduced the stage digests. The
three complete requests also reproduced every readback. The tests never
update the references.

For a deliberate compiler change, keep the old reference, compare the first
changed stage and verify the downstream readbacks before reviewing any digest
changes. For a new capture, establish its expected results with a known-good
revision first. Review the new input, stage, order and output digests together
with the coverage counts in [test_manifest.py](../../tests/gpu/golden/test_manifest.py).
Keep captures, binaries, private logs and GPU data local.
