# Measuring optional Metal fragment variants

Build the realtime worker normally. It uses the supplied pack by default.
New packs already include the guarded composition optimization for matching
fragments. To measure the pack change, leave all sidecar switches off and
compare a reference pack built with `--no-composition-opt` against a default
build, regenerating each index. For the optional sidecar experiments below,
use the reference pack for both arms.
Keep the worker optimizations on in both arms. Compare the same executable
on the same image, preloaded shader index, input sequence and lag policy.
For the control leave the switches below unset. For the candidate set
`PS5_RT_RENDER_16MS=1` and select one or more families.

| Selection | Trusted local directory | Generator |
|---|---|---|
| `PS5_RT_COMPOSITION_OPT=1` | `PS5_RT_COMPOSITION_LIBRARY` | `tools/anyps5/rt16_composition.py` |
| `PS5_RT_SHADER_SPECIALIZATION=1` | `PS5_RT_SHADER_LIBRARY` | `tools/anyps5/rt16_specialize.py` |
| `PS5_RT_ZERO_MODULATION=1` | `PS5_RT_ZERO_LIBRARY` | `tools/anyps5/rt16_zero_modulation.py` |

Only use files generated from trusted local inputs. Embedded digests check
consistency. They cannot establish who produced a file. Keep generated
libraries out of source control. Use separate composition directories for
ordinary and finite-domain builds. Restart the process after changing files
because the worker caches pipelines and fallback selections.

Composition is eligible on the final draw. Earlier draws may use inlining or
guarded zero modulation. Zero modulation takes priority only if the actual
vertex data, bound shaders, target, blend and sampler satisfy its guard.
A missing matching file keeps the original shader. A malformed matching file
or missing required directory is an error. The realtime option
`--no-worker-optimizations` also disables all three families.

For each successful frame, inspect `terminal_draws`, `inline_draws` and
`zero_draws` in `RT_FRAME`. These count pipeline selections including cache
hits. A zero count gives no timing evidence for that family. Always report
the frame range and compare the output, GPU time, worker time and actual
completion intervals. The 1,803-frame SSH script stops before the later
gameplay window. Do not use opening performance as a gameplay estimate.
