# GPU architecture on Apple silicon

The game (the guest) submits a buffer of GPU commands. The runtime checks
which memory the commands can read and write, executes supported work and
publishes the results back to the guest. A copy can finish without producing
a frame. To display an image, the game requests a **flip**, which tells
VideoOut which registered surface to show.

Every title uses the same [Automatic session](README.md). Static or
pretrained ARM64 code runs the [guest CPU](CPU_RUNTIME.md). GPU work begins
when that code calls the graphics driver. A cached ARM64 worker can still
encounter a shader that needs translation.

## From a submission to the screen

```mermaid
flowchart TD
    A["Guest calls the AGC driver"] --> B["Validate and snapshot the command buffer"]
    B --> C{"Which packets are present?"}
    C -->|Renderable draws| D["Resolve draw state, resources and shaders"]
    D --> E["Render supported passes in Metal"]
    C -->|Other work| F["Apply state changes, transfers, waits or compute"]
    E --> G["Publish completed writes and labels"]
    F --> G
    G --> H{"Registered surface flip?"}
    H -->|No| I["Guest results only"]
    H -->|Yes| J["VideoOut retires the flip"]
    J -->|Window active| K["Read the surface and submit a Metal drawable"]
    J -->|Capture requested| L["Save an offscreen readback"]
    J -->|No window or capture| N["Skip readback"]
    K -->|Positive presentation timestamp| M["Count a displayed frame"]
```

The diagram follows completed work. One buffer can mix draws, transfers
and synchronization. Packet order determines which writes a later draw sees.
When the runtime can prove a [conditional draw](../../experiments/live/scoped_child_draw.hpp#L54-L64)
has no effect, it can skip shader execution.

## How the session chooses an executor

At a [driver call](../../experiments/live/scoped_live.cpp#L1100-L1136),
the session pauses guest execution and validates the binding and caller.
The [submission reader](../../src/runtime/agc_submit.hpp) checks the
16-byte descriptor, flags, command alignment and length. The
[snapshot](../../src/runtime/agc_submission.hpp) requires a GPU-readable
range that does not overlap the descriptor. Captures use [one-based queue
IDs](../../experiments/live/scoped_submit.hpp), so guest graphics queue 0
appears as queue 1.

`--stop-after-first-submission` stops here. A result of `submission_ready`
confirms that the runtime read the root commands. It precedes resource
collection, execution and retirement.

The [classifier](../../experiments/live/scoped_queue.hpp) uses packet
boundaries, queue identity and current graphics state. It chooses a decoder
before any writes are published. **Automatic** names the whole launch
path. `Work::automatic` names just one case in the
[dispatch switch](../../experiments/live/scoped_live.cpp#L1191-L1304).

| Work | What the executor does |
| --- | --- |
| Ordered, non-indexed draws | [Collect draw inputs](../../experiments/live/scoped_automatic_inputs.hpp), match the registered target and render the ordered frame. |
| Indexed and mixed passes | [Resolve indices, bindings and dispatches](../../experiments/live/scoped_indexed.hpp). A display pass [writes the linear result back into the tiled guest surface](../../experiments/live/ordered_color.hpp), preserving padding. |
| Initial graphics or command chains | [Stage the first surface](../../experiments/live/scoped_graphics.hpp) or [follow linked command segments](../../experiments/live/scoped_chain.hpp). A segment can finish without a flip. |
| Registers, labels, waits and copies | Update queue state or guest memory. A [synchronization packet](../../experiments/live/scoped_sync.hpp) can complete without a draw. |
| Compute | [Check the program and dependencies](../../experiments/live/scoped_compute_submission.hpp). The runtime implements [specific kernel layouts](../../experiments/live/scoped_compute.hpp) and rejects unsupported ones. |

## How a draw becomes a Metal pass

Follow the [RDNA → SPIR-V → MSL → Metal pipeline](SHADER_PIPELINE.md)
for the compiler inputs, artifacts and checks that connect a guest
program to a Metal draw.

For an ordered non-indexed frame, the [command reducer](../../src/gpu/commands.cpp#L285-L312)
records draws and synchronization events with their packet offsets and
register state. The [executor](../../experiments/live/scoped_automatic.hpp)
matches the attachment to a registered VideoOut buffer. It protects sampled
inputs from conflicting writes and captures required initial contents when
resuming a suspended frame.

1. **Find the program.** The [draw key](../../experiments/gpu/realtime_shader_key.hpp)
   includes the shader programs, active user registers, descriptors, context
   and draw range. Mutable resource contents come from the current submission.
   A key match still requires compatible tools and host settings.
2. **Get the shader.** The [session renderer](../../experiments/live/realtime_launch.cpp#L288-L373)
   can reuse prepared shaders, restore a verified export from the window
   store or request compilation. The [exporter](../../tools/anyps5/export_shader_projection.py)
   produces SPIR-V for the draw. The [pack builder](../../tools/anyps5/metal_pack.py)
   translates the stages to Metal Shading Language and compiles the Metal
   library. If a shader is missing and no compiler is available, the
   renderer reports `realtime_shader_compiler_unavailable`.
3. **Execute in order.** The renderer [validates the draw against the submission](../../src/gpu/compiled_draw.cpp)
   and passes the bindings to [ordered replay](../../experiments/gpu/compiled_artifact.mm).
   A shader cache hit still requires valid resources. If shader reflection
   supplies no upper bound for a fragment storage read, the renderer
   [checks the guard and descriptor](../../experiments/gpu/compiled_artifact.mm#L950-L963)
   and [rejects the read](../../experiments/gpu/compiled_artifact.mm#L1018-L1025)
   without a matching proof for this draw and buffer.

The [window compiler](../../experiments/live/window_shader_config.hpp)
is discovered automatically for windowed Automatic runs without a checkpoint
or an explicit library. See [shader setup and cache behavior](../user_interface/SHADERS.md).

[Indexed color passes](../../experiments/gpu/scoped_indexed.mm#L293-L310) and
[feedback passes](../../experiments/live/scoped_feedback.mm#L115-L133) share
the Metal helper `prepare_color_runs`. For a [translated indexed display pass](../../experiments/live/scoped_indexed.hpp#L181-L185),
the [indexed compiler](../../experiments/live/scoped_indexed_live.mm) has
separate tool settings.

## Guest shader entry points

The table groups callers by the code that produces their shaders. A bypass
runs its own implementation of guest work. None of the bypasses below is
a recovery path for a failed shared compilation.

| Entry and guest stage | Producer | Metal consumer | SPIR-V route |
| --- | --- | --- | --- |
| Automatic full or projected draw, vertex and fragment | [LiveExporter](../../tools/anyps5/export_shader_projection.py) runs [first_draw](../../tools/anyps5/first_draw.cpp) with `--frame` and [metal_pack](../../tools/anyps5/metal_pack.py) | [Compiled draw renderer](../../experiments/gpu/compiled_artifact.mm) loads the linked library | Shared, including triangle barycentric lowering |
| Indexed pair, tail or window, vertex and fragment | [Indexed requests](../../tools/anyps5/indexed_stage_request.hpp) feed the indexed modes of first_draw and [indexed_pack](../../tools/anyps5/indexed_pack.py) | [indexed_pair_functions](../../experiments/gpu/indexed_pair_import.inc) compiles the pinned MSL on device | Shared, including vertex ballot lowering |
| Offline ordered replay and [goldens](../../tests/gpu/golden/check.py), vertex and fragment | The ordered exporter produces the pack used by [offline_render](../../experiments/gpu/offline_render.cpp) | Compiled draw renderer | Shared when replaying the pack |
| Indexed color and feedback, vertex and fragment | [Indexed](../../experiments/gpu/scoped_indexed.mm) and [feedback](../../experiments/live/scoped_feedback.mm) passes embed MSL | Color run pipelines in the same passes | Bypass |
| Live and offline batches, vertex and fragment | [BatchRenderer](../../src/gpu/metal/batch_renderer.mm) emits primitive, procedural, color, filter, composite, interpolation, masked and modulation MSL | BatchRenderer compiles the variants | Bypass |
| Triangle and pixel replay, vertex and fragment | [Offscreen](../../experiments/gpu/offscreen.mm) uses emitted or reference source. [Pixel renderer](../../experiments/gpu/pixel_renderer.mm) uses decoded stage emitters | Offscreen and pixel render pipelines | Bypass |
| Live dispatch, compute | [Scoped compute](../../experiments/live/scoped_compute.hpp) and [indexed dispatch handling](../../experiments/live/scoped_indexed_compute.hpp) recognize specific layouts | CPU write staging or dedicated kernels such as [block move](../../experiments/live/scoped_block_move.mm) and [R16 upload](../../experiments/live/scoped_r16_upload.mm) | Bypass |
| Fill, standalone dispatch and mixed replay, compute | [Fill renderer](../../src/gpu/metal/fill_renderer.mm) and [compute renderer](../../experiments/gpu/compute.mm) emit MSL. Offline [fill](../../experiments/gpu/offline_fill.mm), [clear](../../experiments/gpu/offline_clear.mm) and [upload](../../experiments/gpu/offline_upload.mm) use dedicated kernels | Each renderer builds its own compute pipeline | Bypass |
| First draw control, vertex or pair | first_draw compile and `--pair` modes emit modules and optional metadata | No automatic consumer. [compile_modules](../../tools/anyps5/metal/compile_modules.mm) and [execute_draw](../../tools/anyps5/metal/execute_draw.mm) accept standalone modules | Shared RDNA producer, separate diagnostic Cross bridge |
| Archive graphics and wave probes, vertex or fragment | [archive_spirv](../../tools/anyps5/archive-spirv.md) can supply synthetic state. Wave and [dense fragment](../../tools/anyps5/metal/dense_fragment.md) probes accept modules | [Diagnostic Metal bridge](../../tools/anyps5/metal/metal_stage.hpp) or probe pipelines, sometimes using a compute kernel for a graphics stage | Separate SPIR-V path |
| Archive replay and analyzer, vertex or fragment | [archive_replay](../../tools/anyps5/archive_replay.mm) and [probe](../../tools/shader_analysis/probe.cpp) call vertex_msl or pixel_msl | Archive replay device or [analyzer compiler](../../tools/shader_analysis/metal.mm) | Direct MSL bypass. Decode and IR checks, including compute analysis, have no Metal consumer |
| Generated regression tests, vertex and fragment | [Full and projected fixture](../../tools/anyps5/test_frame_export.py) and [indexed fixture](../../tools/anyps5/test_indexed_pack.py) drive the packers. [Stage contract](../../tools/anyps5/test_stage_compiler.py) starts at assembled SPIR-V | Ordered worker links libraries. Indexed and stage checks inspect MSL and bindings | Shared. Worker doubles exercise the protocol only |
| Emitter and renderer tests, graphics and compute | Archive unit tests and [GPU tests](../../tests/gpu), including [masked](../../tests/gpu/masked_metal.mm) and [executor](../../tests/gpu/metal_executor.mm) cases, use the corresponding direct emitters or fixture source | Source comparisons or test Metal pipelines | Bypass where direct or embedded source is used |

### Shared stage contract

[compile_stage](../../tools/anyps5/stage_compiler.hpp) takes an AnyPS5
`RecompileRequest`. The caller supplies verified RDNA spans, the guest
entry and stage, register and wave state, linkage, target and resource
layout. Keep the backing memory alive through the call. The indexed path
uses bounded resource capture. Each draw keeps its own reflection,
specialization values, push data and resource bindings.

[validate_module](../../tools/anyps5/frame_manifest.py) checks the stage,
single `main` entry and Vulkan 1.1 validity. The [stage translator](../../tools/anyps5/stage_compiler.py)
checks the module digest, Metal entry, slots and varyings. Both packers
compare the result with producer reflection and check linkage before
publishing. The binding map records `translated_spirv_sha256` for the
exact Cross input and `msl_sha256` for the final source. Ordered packs
retain changed modules as files. Indexed pairs retain the original
`.spv` and put changed bytes in `translated_spirv_base64` inside the
hashed stage ABI, preserving the eight-file manifest. Use the ordered
toolchain record or indexed ABI to identify the validator and Cross builds.

Host presentation, surface transport and readback do not establish guest
shader coverage. A successful translation alone establishes neither
pipeline execution nor a visible frame.

## When results become visible

**Guest memory.** The [write set](../../experiments/live/scoped_write_set.hpp)
checks that mappings and captured inputs still match before committing
staged writes. On cancellation or a write failure, it tries to restore
the original bytes and reports `scoped_write_rollback_failed` if restoration
fails. [Queue completion](../../experiments/live/queue_completion.hpp)
publishes writes before advancing a display slot. The [queue test](../../tests/runtime/queue_completion.cpp)
checks that a failed write leaves the slot unretired and sends no flip
notification.

**GPU-only direct memory.** On Automatic, the [mapping owner](../../src/services/scoped_map.hpp)
can share one whole physical range across disjoint virtual views when the
[engine](../../src/cpu/fex_memory.cpp) supports it. All views must be
GPU-only and unpinned. Writes through either view reach the same bytes.
The guest CPU cannot access them. The write set rejects conflicting
accesses through different views before publication. Release the whole
group together. Checkpoints cannot represent a live alias group.

**Guest progress.** A queue can accept work before it finishes (retires).
For example, a compute submission waiting on an external label can advance
its queue serial while the job is pending. The session [checks the wait
again](../../experiments/live/scoped_live.cpp#L517-L538) before counting
the submission as retired. A blank flip can advance [VideoOut](../../experiments/live/scoped_video.hpp)
without supplying an image.

**Host presentation.** After a surface flip retires, [readback](../../experiments/live/scoped_readback.hpp#L192-L222)
uses the registered slot, dimensions and layout. With no window and no
`PS5_SCOPED_READBACK_DIR`, the runtime skips this step. A window receives RGBA
pixels and submits a separate draw to a Metal drawable. The
[window](../../experiments/live/window.mm#L105-L184) can drop work under
backpressure or when no drawable is available. Its completion callback
counts completed commands. Only a positive `presentedTime` increments
`shown` and triggers `WINDOW first_presented=1` on the first presentation.

## Where to investigate

| Observation | Next check |
| --- | --- |
| The guest stopped before dispatch | Check the [runtime report](../testing/RUNTIME.md) and the requested stop condition. |
| Submissions retired but no surface appeared | [Replay the stream](../testing/GPU_REPLAY.md) and look for a registered flip and its writer. |
| The correct slot contains stale pixels | [Check attachment versions, bindings and write order](../testing/METAL.md). |
| The window reports completed work but no presentation | Check `shown`, `failed` and the drop reasons in the [window diagnostics](../user_interface/README.md#trace-a-missed-frame). |

The [synthetic frame queue](../../src/gpu/queue.hpp) isolates a triangle
and fence transitions. [Offline replay](../../experiments/gpu/offline_stream.cpp)
checks captured submissions without a running guest. For a live game, verify
[presentation and input in the same session](../testing/RUNTIME.md#proposed-two-game-qualification).
