# Working on the shared game runtime

Start with the [macOS build](../README.md#build-and-test) and the
[Automatic launcher](user_interface/README.md). Each launch creates a fresh
session through the same path. The selected code determines which program
the worker runs.
Check [project status](STATUS.md) for the last observed result
on each title and the issues that track the remaining work.

## Choose how to prepare ARM64 code

- **New selection.** Enable [static recompilation](architecture/STATIC_COMPILATION_ARCHITECTURE.md).
  The launcher builds or reuses a signed worker before execution. The
  recommended setup explicitly enables this option.
- **Existing trace and profile.** Generate a [pretrained program](architecture/PRETRAINED.md)
  and link it in a separate build. Use a registry for multiple images.
  The runtime checks the selected image before admitting the program.

The [session walkthrough](architecture/README.md) explains how both paths
reach the same services and renderer. It also describes the first-touch
default and the checked fallback dependencies.

## Find the first missing result

| Observation | Next check |
| --- | --- |
| The picker cannot prepare the selected source | [Inspect the executable, modules and imports](testing/INSPECTION.md) |
| A worker was found, but execution is uncertain | [Check admission and native instruction counts](benchmarking/README.md#generated-startup-run) |
| A session stops at an import | [Read the runtime report and reproduce the failure from a checkpoint](testing/RUNTIME.md) |
| A submission was recorded, but no frame appeared | [Replay a stream](testing/GPU_REPLAY.md) and [diagnose shader preparation](user_interface/SHADERS.md) |
| A frame appeared, but controls or restart failed | [Check input and presentation](user_interface/README.md) with the [generated scene](../apps/macos/README.md) |
| Startup or rendering got slower | [Measure preparation, execution and presentation separately](benchmarking/README.md) |

For a change that affects game selection, follow the [testing guide](testing/README.md)
and compare fresh sessions in A → B → A order. A generated check covers
the behavior it exercises. Record live input and presentation separately.

## Maintain the guides

Use [AGENTS.md](../AGENTS.md) for the review process and keep private inputs
out of [reports](SECURITY.md). Put reproducible commands in the relevant
guide. Link the implementation and a check that distinguishes success from
a skip. Put title-specific observations in [project status](STATUS.md)
with the tested revision and evidence. The [archive](legacy/README.md)
preserves older procedures, decisions and measurements.
