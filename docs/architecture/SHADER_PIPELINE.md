# Guest shaders on Apple silicon

**RDNA → SPIR-V → MSL → Metal** is the compiler path for ordered graphics
draws in [Automatic](README.md) and for translated indexed draws. The
guest supplies RDNA machine code. AnyPS5 compiles it to SPIR-V, an
intermediate representation. SPIRV-Cross converts that module into Metal
Shading Language (MSL). Metal compiles the source and executes the draw
with the resources visible at that point in the command stream.

The goal of [shader unification](https://github.com/coma8765/gta5-port-macos/issues/2543)
is to use this path for every guest shader. Compute, some graphics
executors and offline tools still have separate implementations.

## Follow one ordered draw

```mermaid
flowchart TD
    A["Resolve registered RDNA programs and draw state"] --> B{"Compatible shader artifact?"}
    B -->|Miss| C["AnyPS5 compiles vertex and fragment SPIR-V"]
    C --> D["Validate SPIR-V and translate to MSL with SPIRV-Cross"]
    D --> E["Check stage interfaces and link a Metal library"]
    E --> F["Validate the artifact against the original draw"]
    B -->|Hit| F
    F --> G["Select a Metal pipeline, bind resources and encode the draw"]
    G --> H["Make completed writes visible in command order"]
```

The [command reducer](../../src/gpu/commands.cpp) records the register
state and packet offset of each draw. The [draw key](../../experiments/gpu/realtime_shader_key.hpp)
includes both registered programs, active user registers, descriptors,
shader context and draw range. For example, identical fragment instructions
can require different color export mappings. A shader file alone cannot
establish which mapping the draw used.

The [session renderer](../../experiments/live/realtime_launch.cpp) checks
prepared and in-memory entries, then attempts a restore from the window
store. If only some draws miss, it can send a **projection** containing
just the missing work. An explicit refusal of that request allows a retry
with the full capture through the same compiler. A failed import, timeout
or cancellation stops the attempt. A required miss without a configured
compiler can report `realtime_shader_compiler_unavailable`.

### What the compiler produces

For a full request, the [exporter](../../tools/anyps5/export_shader_projection.py)
checks `frame.ps5s` against the ready marker and `registration.json`.
Projected requests use a reduced capture. Follow a draw through these
files using its ordinal and packet word offset within that request.

| Step | Output | What to check |
| --- | --- | --- |
| [Resolve and compile RDNA](../../tools/anyps5/first_draw.cpp) | `export/frame.json`, `.spv` modules and per-draw reflection | `first_draw --frame` resolves the active entries, stage inputs and wave modes. Each draw records the available stages and any missing inputs. |
| [Validate SPIR-V](../../tools/anyps5/frame_manifest.py) | Verified module identities and entry points | Match the capture, packet order, module digests and reflection. `spirv-val` checks modules against the `vulkan1.1` target environment. |
| [Generate MSL](../../tools/anyps5/metal/translate_stage.cpp) | `.metal` source and a binding map | Check the execution model and map `main` to `vertex_main` or `fragment_main`. The map identifies Metal resource slots and stage inputs and outputs. |
| [Build the ordered pack](../../tools/anyps5/metal_pack.py) | `.air` objects, linked `.metallib` libraries and `pack/pack.json` | Check the binding map against compiler reflection and match vertex outputs to fragment inputs. The [pack verifier](../../tools/anyps5/metal_pack_verify.py) checks the artifacts before publication. |

Reflection describes the resources and interface a compiled stage expects.
This information travels with the code even when several draws share it.

- **One program can produce multiple variants.** For supported triangle
  draws the pack builder can rewrite how the stages pass barycentric
  coordinates. It validates the rewritten SPIR-V again. When present,
  `translated_spirv_sha256` identifies the module used for translation and
  `module_sha256` identifies the original.
- **Multiple draws can share a library.** Each draw retains its own
  reflection and packet identity. The importer maps projected results
  back to the original draws and [checks the bindings](../../src/gpu/compiled_draw.cpp)
  before admitting the artifacts.

### From a library to a draw

The [Metal renderer](../../experiments/gpu/compiled_artifact.mm) combines
the two functions with the vertex layout, attachment format, blend
equations and channel write mask. It can reuse a compatible render
pipeline or create one from that description. A library hit can still
require a new pipeline.

Suppose one draw writes a texture and a later draw samples it. The
later draw can reuse compiled code while the texture contents change.
Ordered replay must bind the version produced by the preceding write.
It also checks the ranges that each stage can access. If reflection
gives no upper bound for a fragment storage read, the renderer requires
a matching proof for that packet and buffer element. A missing proof
can stop the draw with `unbounded_compiled_storage_read` even after the
library has linked.

## Where the paths differ

| Path | Current behavior |
| --- | --- |
| Translated indexed draws | The [indexed packer](../../tools/anyps5/indexed_pack.py) validates the pair and publishes SPIR-V, MSL and binding data with a manifest. The [indexed importer](../../experiments/gpu/indexed_pair_import.inc) verifies the files against the expected manifest digest. `indexed_pair_functions` then compiles the MSL through the Metal device. |
| Specialized graphics | Some [indexed color](../../experiments/gpu/scoped_indexed.mm) and [feedback](../../experiments/live/scoped_feedback.mm) passes use embedded shaders. The [batch renderer](../../src/gpu/metal/batch_renderer.mm) can emit MSL directly from decoded programs. |
| Compute | The current SPIRV-Cross bridge accepts graphics stages only. [Live compute](../../experiments/live/scoped_compute.hpp) handles specific dispatch patterns. The [fill renderer](../../src/gpu/metal/fill_renderer.mm) generates a Metal kernel directly. |
| Offline analysis | The [standalone probe](../../tools/shader_analysis/probe.cpp) reports `direct_msl` separately from decode and IR checks. The [archive SPIR-V diagnostic](../../tools/anyps5/archive-spirv.md) can use synthetic draw state. Neither result establishes live execution. |

Under the proposed design, every guest draw or dispatch must trace back
to validated SPIR-V, including on a cache hit. Missing state or failed
translation must stop that operation before it commits writes. A direct
MSL emitter cannot substitute for the failed stage. Host operations such
as [presenting an existing surface](../../experiments/live/window.mm)
remain separate from guest shader execution.

## Verify a result

From the repository root, run the [generated exporter test](../../tools/anyps5/test_export_shader_projection.py)
without a game or Metal device.

```sh
python3 -B tools/anyps5/test_export_shader_projection.py
```

The fixture uses stand-in compiler tools. It checks two draw records
sharing one library, changed bindings, cache invalidation and rejection
of incomplete results. For real submissions, keep captures and logs
private and distinguish the following observations.

| Observation | Evidence |
| --- | --- |
| The pair linked | The ordered pack reports a translated pair. Its `bound`, `rendered` and `presented` fields are still false. |
| The GPU executed the work | Use the [Metal replay checks](../testing/METAL.md#verify-the-ordered-renderer) to verify completion and compare the written resources with expected values. |
| The window showed a surface | Check the [presentation timestamp](GPU_RUNTIME.md#when-results-become-visible) for the retired flip. Test input response separately. |

For a failure, find `RT_SHADER_FAILURE` in the session log or
`first_failure` in the [shader report](../../tools/shader_report.md).
Match the sequence, stage and optional draw ordinal to the request. Use the
[cold and warm checks](../user_interface/SHADERS.md#cold-launch-and-warm-restart)
to isolate reuse from compilation.
