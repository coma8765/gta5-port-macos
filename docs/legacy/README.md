# Historical experiments and plans

Use the [current guides](../README.md) to build, launch and test.
The notes here preserve the decisions, rejected approaches and measured
results behind the shared runtime. Their flags, paths, default settings
and pending tasks belong to the revisions they describe. To reproduce a
result, use the recorded revision and inputs. The [earlier repository
README](https://github.com/coma8765/gta5-port-macos/blob/5480f529554a49bb7cf7254f38786ee73171c4166cbcbfbcdd912658613afeda/README.md)
has the former setup and startup procedures.

## Where the procedures moved

| Earlier work | Current guide |
| --- | --- |
| Title-specific startup and separate engine launches | [Automatic sessions](../architecture/README.md) and [current results](../STATUS.md) |
| Static owners, first-touch experiments and recorded traces | [Static compilation](../architecture/STATIC_COMPILATION_ARCHITECTURE.md) or [pretrained programs](../architecture/PRETRAINED.md) |
| Import inventories and scoped startup | [Source inspection](../testing/INSPECTION.md) and [runtime validation](../testing/RUNTIME.md) |
| Live window, prepared shader bundles and captures | [Launcher](../user_interface/README.md), [shader setup](../user_interface/SHADERS.md) and [GPU replay](../testing/GPU_REPLAY.md) |
| Timing or comparing a build | [Benchmarking](../benchmarking/README.md) and [reference comparisons](../architecture/STATIC_REFERENCE.md) |
| Team process and reporting | [Agent instructions](../../AGENTS.md) and [reporting guidance](../SECURITY.md) |

## CPU experiments

- **Preparing code.** [Static compilation](arm-static.md), [native dispatcher](arm-native.md),
  [cold start](arm-cold-start.md), [loop recipe cache](arm-recipe-cache.md),
  [frame flow](arm-frame-flow.md) and [adapter training](cpu-pgo.md).
- **Memory and control flow.** [Inventory](arm-inventory.md), [direct memory](arm-direct-memory.md),
  [object grants](arm-object-study.md), [stack](arm-stack-study.md),
  [indexed loops](arm-loops.md), [arena](arm-arena.md) and [fixed reads](arm-fixed-study.md).
- **First-touch design.** [Backend study](cold-backend.md), [ownership](cold-first-touch.md),
  [observations](cold-observation.md) and [recompilation](cold-rebuild.md).
- **Loads and stores.** [Scalar loads](cold-load-tail.md), [narrow moves](cold-narrow.md),
  [sign extension](cold-movsxd.md), [immediate stores](cold-store-imm.md)
  and [stack operations](cold-stack.md).
- **Instruction coverage.** [Comparisons](cold-compare.md), [conditions](cold-condition.md),
  [multiplication](cold-imul.md), [negation](cold-neg.md), [shifts](cold-shift.md),
  [subtraction](cold-sub32.md) and [VEX](cold-vex.md).
- **Earlier execution strategies.** [FEXCore](fexcore.md), [memory mapping](fex-memory.md),
  [native loop bridge](fex-invert.md), [block traces](fex-n0.md),
  [static regions](fex-static-regions.md), [ARM64 batching](native-arm64-batching.md)
  and [Rosetta](rosetta-cpu.md).

## Runtime, graphics and measurements

- [Runtime integration](runtime-integration.md), [first read](scoped-first-read.md),
  [failure reports](scoped-runtime-validation.md) and [checkpoints](scoped-checkpoints.md).
- [Interactive window](live-window.md), [offline replay](offline-gpu-replay.md),
  [shader investigation](graphics-archive.md), [fragment variants](realtime-shader-variants.md)
  and [shader compatibility](shader-matrix.md).
- [Session timing](session-bench.md), [SSH frame runs](ssh-bench.md),
  [static coverage](static-coverage.md) and [shared-memory transfers](uma-transfers.md).

## Plans and milestone evidence

- **Platform.** [Roadmap](plan/ps5-macos-platform/PLAN.md),
  [review process](plan/ps5-macos-platform/PROCESS.md),
  [integration](plan/ps5-macos-platform/STEP2.md),
  [startup qualification](plan/ps5-macos-platform/STEP5AB.md),
  [bounded execution](plan/ps5-macos-platform/STEP5C.md),
  [libc returns](plan/ps5-macos-platform/STEP5D.md) and
  [parallel services](plan/parallel-platform-services/PLAN.md).
- **Animal Well.** [First playable session](plan/animal-well-mvp/PLAN.md),
  [initial assignments](plan/animal-well-mvp/TASKS.md),
  [execution experiments](plan/animal-well-mvp/EXECUTION.md),
  [first Metal draw](plan/animal-well-mvp/GRAPHICS.md) and
  [compiled draw replay](plan/animal-well-mvp/COMPILED_DRAW_REPLAY.md).
- **Multiple applications.** [Unification design](plan/game-unification/PLAN.md),
  [migration results](plan/game-unification/STATUS.md),
  [second-title protocol](plan/second-title/PLAN.md) and
  [third application](plan/shared-guest/PLAN.md).

## Files still read by code

The [service inventory](animal-well-services.csv) is an input to
[provider tests](../../tests/provider_inventories.py) and the
[import analyzer](../../tools/analyze_imports.py). The
[result schema](plan/ps5-macos-platform/result.schema.json) is read by
[serialized CPU tests](../../tests/cpu/test_serialized.py).
Keep those paths stable when reorganizing the archive.
The [old reporting page](SECURITY.md) links to the current guide.
