# Working on the shared game runtime

Start with the [macOS build](../README.md#build-and-test) and the
[Automatic launcher](user_interface/README.md). Each launch creates a fresh
session through the same path. The selected code determines which program
the worker runs. Check [project status](STATUS.md) for the last observed
result on each title and the issues that track the remaining work.

## Choose how to prepare ARM64 code

- **New selection.** Enable [static recompilation](architecture/STATIC_COMPILATION_ARCHITECTURE.md).
  The launcher builds or reuses a signed worker before execution. The
  recommended setup explicitly enables this option.
- **Existing trace and profile.** Generate a [pretrained program](architecture/PRETRAINED.md)
  and link it in a separate build. Use a registry for multiple images.
  The runtime checks the selected image before admitting the program.

The [session walkthrough](architecture/README.md) explains how both paths
reach the same services and renderer. The [CPU runtime](architecture/CPU_RUNTIME.md)
covers admission, memory access and checked fallback. The
[GPU architecture](architecture/GPU_RUNTIME.md) follows command buffers
through shader translation, Metal rendering and presentation.

## Find the first missing result

| Observation | Next check |
| --- | --- |
| The picker cannot prepare the selected source | [Inspect the executable, modules and imports](testing/INSPECTION.md) |
| A worker was found, but execution is uncertain | [Check admission and native instruction counts](benchmarking/README.md#generated-startup-run) |
| A compiled block and the reference disagree | [Isolate the CPU behavior](testing/CPU.md) and [compare coverage](benchmarking/CPU.md) |
| An import has a name but no working service | [Check the identity and provider](testing/IMPORTS.md) |
| A session stops at an import | [Read the runtime report and reproduce the failure from a checkpoint](testing/RUNTIME.md) |
| A submission was recorded, but no frame appeared | [Replay a stream](testing/GPU_REPLAY.md) and [diagnose shader preparation](user_interface/SHADERS.md) |
| A draw produced stale or incorrect pixels | [Trace the draw and its attachments in Metal](testing/METAL.md) |
| A frame appeared, but controls or restart failed | [Check input and presentation](user_interface/README.md) with the [generated scene](../apps/macos/README.md) |
| Startup or rendering got slower | [Measure preparation, execution and presentation separately](benchmarking/README.md) |
| Repeated menu runs differ | [Compare flip images and cache state](benchmarking/SESSIONS.md#check-six-menu-runs) |

For a change that affects game selection, follow the [testing guide](testing/README.md)
and compare fresh sessions in A → B → A order. Use the [two-game qualification
plan](testing/RUNTIME.md#proposed-two-game-qualification) to check live input,
presentation and isolation across launches.

## Maintain the guides

Use [AGENTS.md](../AGENTS.md) for the review process and keep private inputs
out of [reports](SECURITY.md). Put reproducible commands in the relevant
guide. Link the implementation and a check that distinguishes success from
a skip. Put title-specific observations in [project status](STATUS.md)
with the tested revision and evidence. For a retired experiment, use Git
history to find the instructions and measurements from that revision.
