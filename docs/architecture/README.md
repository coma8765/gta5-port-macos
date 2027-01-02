# Automatic sessions on Apple silicon

Use the same **Automatic** launch path for Animal Well, The Pathless and
Vampire Survivors. The selected executable, its dependencies and the operations
it requests determine what the runtime can do. See the [project status](../STATUS.md)
for reports from specific builds and runs.

| Component | Responsibilities |
| --- | --- |
| [CPU runtime](CPU_RUNTIME.md) | Program admission, instruction dispatch, guest memory and service calls |
| [GPU architecture](GPU_RUNTIME.md) | Command submission, shader binding, Metal rendering, guest flips and window presentation |
| [Guest shader pipeline](SHADER_PIPELINE.md) | RDNA → SPIR-V → MSL → Metal, shader reuse and verification of a draw |

## From selection to display

1. **Select a source.** The [picker](../../apps/macos/SourceSession.mm)
   records the inspected executable's digest by default. The
   [launcher](../../apps/macos/StartupModes.hpp) requests `ps5_live --window SOURCE --auto`. A headless run uses
   `ps5_live SOURCE --auto`. With static launch enabled, the
   [preparation helper](../../tools/arm_prebuild.py) supplies the matching
   signed worker first.
2. **Load the session.** The [CLI](../../experiments/live/main.cpp#L432-L496)
   routes both launches to [`run_live_session`](../../experiments/live/scoped_live.cpp#L2118-L2198).
   Packages and extracted folders share one file tree interface.
   The session checks the selected entry. The [loader](../../src/loader/)
   resolves imports against the [service providers](../../experiments/live/provider_catalog.hpp).
   **Prepare** checks startup without executing guest instructions.
3. **Admit the CPU program.** The [session](../../experiments/live/scoped_live.cpp#L698-L710)
   requires an active ARM64 dispatcher before guest execution or checkpoint
   restore. The dispatcher controls execution and can request checked fallback.
   The [runtime](../../experiments/live/scoped_live.cpp) schedules guest
   threads and handles calls to [platform services](../../src/services/).
4. **Process GPU work.** The [GPU runtime](GPU_RUNTIME.md#how-the-session-chooses-an-executor)
   checks the submitted packets and selects an executor. Draws can require
   [Metal shaders](GPU_RUNTIME.md#how-a-draw-becomes-a-metal-pass).
   Copies and synchronization can complete without a frame.
5. **Present a surface.** After VideoOut retires a surface flip, the
   [window](GPU_RUNTIME.md#when-results-become-visible) can submit it for
   display. A positive presentation timestamp confirms it was shown.

## How the ARM64 code is prepared

- **Static compilation** is enabled in the [recommended build](../../README.md#build-and-test).
  The CMake option defaults to off. The [static compiler](STATIC_COMPILATION_ARCHITECTURE.md)
  discovers code from the loaded images without a training trace. A repeat
  launch can reuse a signed worker after verifying its cache entry.
- **[Pretrained ARM64 programs](PRETRAINED.md)** use a separate build. The
  [offline generator](../../tools/arm_native.py#L953-L966) uses a recorded
  execution trace to select graphs. CMake can link a trusted generated
  header (`PS5_ARM_NATIVE_HEADER`) or a [registry of programs](../../src/cpu/native_programs.cmake)
  (`PS5_ARM_NATIVE_HEADERS`).
  The [dispatcher](../../src/cpu/arm_native.cpp#L943-L981) must still match
  the loaded code. The picker has no separate pretrained mode.
- **First-touch compilation** remains available in a compatible build without
  a prelinked program. The [compiler](../../src/cpu/cold_compiler.cpp) prepares
  code during execution.

[Clang profile training](../../src/cpu/train.cmake) uses synthetic CPU tests
to optimize the adapter. It supplies no guest program. Static launch requires
automatic profile training to be off.

FEXCore and Unicorn are deprecated as standalone live execution strategies.
The live build still needs them for
[checked fallback](STATIC_COMPILATION_ARCHITECTURE.md#dispatch-and-checked-execution).
[Reference engines](../../src/cpu/targets.cmake#L62-L73) remain available
to synthetic controls and differential tests. Failure to admit an ARM64
session stops the launch.

For details on memory access, service returns and the first-touch compiler,
see [CPU execution and memory](CPU_RUNTIME.md). Use the
[CPU tests](../testing/CPU.md) to check those boundaries and the
[CPU measurement guide](../benchmarking/CPU.md) to interpret coverage
and timing.

## What to verify

Use the [generated two-run check](STATIC_COMPILATION_ARCHITECTURE.md#trace-a-generated-guest-twice)
to distinguish cache reuse, admission and actual native execution. The
[registry test](PRETRAINED.md#test-registry-selection-without-private-inputs)
exercises selection and rejection with generated programs. To identify how a program was built,
keep its generator arguments and build settings private and record the
method in the report. Both static and pretrained programs can log
`ARM_STATIC_OWNER admitted=1`.

Run the
[cold build audit](COLD_BUILD_AUDIT.md) to measure worker preparation and
[reference comparisons](STATIC_REFERENCE.md) to check behavior. The
[discovery plan](STATIC_DISCOVERY_PLAN.md) and [call fusion study](STATIC_CALL_FUSION.md)
record earlier compiler investigations and their limits.
