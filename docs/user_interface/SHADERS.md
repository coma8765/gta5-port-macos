# Metal shaders in Automatic

The [static picker](README.md#start-the-static-picker) prepares ARM64 code
for the selected source. The renderer separately resolves Metal shaders
from submitted draw state. A reused CPU worker can still encounter a draw
that needs compilation.

## Shared shader tools

Use one trusted compiler installation outside all game directories.
The [CMake defaults](../../experiments/live/targets.cmake) select
`build/shader-tools`, the configured Python interpreter and
[`live_export_worker.py`](../../tools/anyps5/live_export_worker.py).
To use an existing installation, set `TOOL_ROOT` to its absolute path
and update the configured static build before launching the picker.

```sh
cmake -S . -B build -DPS5_WINDOW_SHADER_TOOLS="${TOOL_ROOT:?Set TOOL_ROOT to the compiler directory}"
cmake --build build --target ps5_ui
```

The [tool checks](../../experiments/live/window_shader_config.hpp) expect
these paths under the installation root. See the [compiler](../../tools/anyps5/README.md)
and [Metal translation](../../tools/anyps5/metal/compile-modules.md) guides.

```text
compiler-x86-build/first_draw
metal-build/translate_stage
spirv-tools-build/tools/{spirv-val,spirv-as,spirv-dis}
apple-toolchain/mounted/Metal.xctoolchain/usr/metal/current/bin/{metal,metallib,metal-nm,air-validate}
```

The Metal lookup falls back to `32023/bin` if `current/bin` is absent.
An absolute `METAL_BIN_DIR` can point to another installation of the
four Metal tools. Leave `PS5_WINDOW_SHADER_EXPORTER` unset to use the
configured compiler directory.

## Cold launch and warm restart

1. For a cold check, use a fresh build under a clean parent with the same
   compiler installation. The [Automatic session](../../experiments/live/main.cpp)
   also checks for a prepared `optimized/index.json` **beside** the build
   directory. A pre-existing index changes what the test measures.
2. Launch an authorized source with **Automatic**. In the terminal, check
   `ARM_PREBUILD` for `cache_hit`. Record the first visible result, input
   response and any stop reason. Close the window and wait for the picker.
3. Select the same source and launch again with the same build. Compare
   the observed results. A change to the build or executable can invalidate
   the [worker cache](../architecture/STATIC_COMPILATION_ARCHITECTURE.md#worker-cache).

| Local state | What it contains |
| --- | --- |
| `build/.arm-static/` | Signed workers and manifests keyed by the build and selected program |
| `build/.window-shader-store/` | Persistent shader entries referencing verified exports |
| `build/.shader-requests.*` | Private request and export data created for compiler sessions |

Keep the store and its referenced exports together. Use a fresh parent
for another cold check. Keep all three directories private. For a separate
comparison of prepared, restored and missing shader lookups, use the
[shader report](../../tools/shader_report.md) with matching diagnostic logs.

## Diagnose a miss

- If `optimized/index.json` is absent, Automatic can compile on demand.
  A malformed [version 2 index](../../experiments/gpu/realtime_shader_cache.mm)
  stops setup. Use a clean parent to isolate a suspect index.
- Existing entries may still work without a compiler. On a required miss,
  check the picker details. For `missing_shader_tool_first_draw`, check
  the executable under `compiler-x86-build`. For `untrusted_shader_tool_*`,
  check that the configured paths and their symlink targets are outside
  the selected source.

## Generated renderer checks

Run these checks separately on a Metal host with the shared tools.
The [renderer tests](../../tests/live/automatic_renderer.py) exercise
failure reports and pixel comparisons across fresh and reused draws.
The [session test](../../tests/live/automatic_sessions.py) checks restart,
cancellation and rejection of stale compiler output.

```sh
cmake --build build --target automatic_renderer_test automatic_sessions_test
ctest --test-dir build --parallel 1 --no-tests=error --output-on-failure \
  -R '^live[.]window[.]automatic_(errors|compiler|sessions)$'
```

Confirm that all three ran. A skipped compiler or device check leaves
that coverage unverified. These generated readbacks exercise the renderer
independently of a live game.
