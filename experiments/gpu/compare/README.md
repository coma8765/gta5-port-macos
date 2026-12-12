# Direct Metal and SPIR-V through MoltenVK

**Keep direct Metal for the current synthetic renderer.** Both routes passed
the same pixel and synchronization checks on an Apple M3 Pro. Metal had
lower warm p95 and peak process memory. MoltenVK finished the first render
sooner. The comparison covers synchronous offscreen readback at 32×32.
It measures neither live game performance nor presentation latency.

## Reproduce

Use the root build prerequisites on Apple silicon. The default build needs no
Vulkan SDK. For the optional comparison, install Vulkan headers, the MoltenVK
dynamic library, glslang and SPIRV-Tools. For example, with Homebrew run
`brew install vulkan-headers molten-vk glslang spirv-tools`. CMake also accepts
a local SDK prefix via `-DCMAKE_PREFIX_PATH=/path/to/prefix`. It looks for
`include/vulkan/vulkan.h`, `lib/libMoltenVK.dylib` and the two tools in `bin`.
The experiment links directly to MoltenVK. It needs no ICD configuration.

```sh
cmake -S . -B build-compare -DCMAKE_BUILD_TYPE=Release -DPS5_CPU=OFF -DPS5_GPU_COMPARE=ON
cmake --build build-compare --parallel
ctest --test-dir build-compare -R gpu.comparison --output-on-failure
cmake --build build-compare --target gpu_benchmark
```

For JSON alone, run the following without concurrent builds or tests.

```sh
python3 experiments/gpu/compare/benchmark.py build-compare/experiments/gpu/compare/gpu_compare
```

The C++ executable also accepts `--verify`, `--metal` or `--moltenvk`.
Keep its generated SPIR-V modules in the build tree. Missing build tools fail
configuration when explicitly enabled. A missing device returns 77 and the
pixel test is skipped. A failed check produces no backend recommendation.

## What is compared

[workload.cpp](workload.cpp) decodes one submission and translates one vertex
and fragment pair per draw. The verification pass feeds the same immutable
triangle and shader pair to both renderers. The timed processes independently
decode the same sequence. Both use the translated clip positions and UVs, a
nearest-sampled 2×2 texture, an RGBA8 target and the decoded clear and blend
state. Both host shader implementations are fixed for this synthetic subset.
The Vulkan vertex shader negates clip Y for the positive-height viewport.

| Draw in cycle | RGB operation | Gain | Blend | Texture |
| --- | --- | ---: | --- | --- |
| 1 | Identity | 1 | Source over | Original |
| 2 | Identity | 0.5 | Source over | Reuse |
| 3 | Invert | 0.5 | Disabled | Changed bytes at the same address |
| 4 | Swap red and blue | 0.5 | Source over | Same bytes at a new address |

The build compiles both GLSL stages for Vulkan 1.1, then runs `spirv-val`
before publishing each module. Each backend submits and waits twice. It reads
back the clear, loads the attachment, draws and reads back the result. The
Metal event must remain zero after clear and reach the decoded fence after
draw. The Vulkan clear fence must complete while the draw fence is unsignaled,
then both must be signaled. The harness checks sequential guest fence IDs.
There are no flips or presentation credits.

The verification pass repeats the cycle twice and checks both outputs against
independent values and each other. All 1,024 clear pixels and 496 exterior
pixels must match exactly. The 496 interior pixels allow one level per RGBA
channel. Only the draw's 32 diagonal pixels are excluded for edge fill rules.
The default headless test uses a CPU reference and deliberate pixel errors.

## Release measurements

Apple M3 Pro, arm64 macOS 26.7.3, Apple Clang 21, MoltenVK 1.4.2,
Vulkan headers 1.4.363.0, glslang 16.7.0 and SPIRV-Tools 2026.4.
Medians of four fresh processes per route, alternating the first route in
each pair. Each process checks 20 warmup draws and 1,000 timed draws through
fence 1,020. The timer excludes decoding and CPU pixel comparisons. It
includes uploads, encoding, synchronization and both readbacks.

| Metric | Direct Metal | MoltenVK |
| --- | ---: | ---: |
| First pipeline creation | 1.352 ms | 1.520 ms |
| First render including renderer setup | 42.870 ms | 20.814 ms |
| Warm p50 | 0.524 ms | 0.682 ms |
| Warm p95 | 0.612 ms | 0.759 ms |
| Range of four warm p95 values | 0.491–0.694 ms | 0.746–0.851 ms |
| Peak resident memory | 20.1 MiB | 23.8 MiB |

A second invocation of the CMake benchmark target also selected Metal. Its
median p95 values rose to 0.802 ms for Metal and 3.446 ms for MoltenVK.
The synchronous waits make the absolute timings sensitive to host scheduling.
Treat these as local observations, with no assumption of a fixed speedup.

First pipeline creation includes source compilation and pipeline creation
on Metal, or loading validated modules and creating the Vulkan pipeline on
MoltenVK. GLSL compilation and SPIR-V validation happen at build time.
These are process-cold measurements. System shader caches were left intact.
Peak RSS uses macOS `getrusage` for the whole process. The same executable
links both APIs, and each measured process initializes one renderer.

The decision uses median warm p95 with a provisional 16.67 ms ceiling. If
both routes miss the ceiling the report selects neither. Within 10% and
under budget, prefer the smaller implementation. The Metal implementation
is about 150 lines including MSL in [offscreen.mm](../offscreen.mm).
The Vulkan implementation is about 440 lines across the renderer, pipeline
and GLSL stages, with explicit barriers, staging, descriptors and allocation.
Line counts approximate maintenance surface. Revisit the result with larger
targets, asynchronous frames and real submissions as those become available.
