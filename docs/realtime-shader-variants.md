# Measuring optional Metal fragment variants

Build the realtime worker normally. It uses the supplied pack by default.
New packs enable shared arithmetic inlining and read-only fragment buffer
promotion by default. For a reference pack pass both
`--no-inline-precise-metal-ops` and `--no-constant-fragment-buffers`.
Compare the packs with sidecar switches off and regenerate each index.
For the optional sidecar experiments below, use the reference pack for
both arms.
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
libraries out of source control. Restart the process after changing files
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

## Guarded arithmetic on the terminal draw

To compare the existing composition shader with the pack builder's guarded
FP32 pass, generate two private libraries from the same trusted frame.

```sh
python3 tools/anyps5/rt16_composition.py "$FRAME" "$METAL_TOOLS" "$CONTROL"
python3 tools/anyps5/rt16_composition.py "$FRAME" "$METAL_TOOLS" "$TRIAL" --scalar-regions
```

Use separate directories. The trial directory must start empty or be new.
Keep its `.rt16-scalar-regions` marker so the generator can prevent accidental
mixing. Both variants have identical runtime lookup keys. The generator
rejects an unchanged shader, including an already optimized fragment.
The guards keep the original scalar code for unsupported values and leave
texture reads outside the guarded branches. Compiler flags stay the same.

Enable `PS5_RT_RENDER_16MS=1` and `PS5_RT_COMPOSITION_OPT=1` for **both**
runs. Set `PS5_RT_COMPOSITION_LIBRARY` to the corresponding directory and
restart between runs. Verify equal terminal activation, full RGBA and
attachment bytes before timing. Measure completion latency and spacing
separately. Extra branches and code size can make the candidate slower.

## Persistent replay pipeline archives

The worker and offline ordered replay reuse pipeline states per immutable Metal library and
fixed-function configuration. Variants of that configuration share their
original vertex and fragment entry points. Replacement fragments still
undergo their identity checks. The Metal library loader retains the validated
byte owner for the lifetime of its dispatch data.

To measure Metal binary reuse across worker launches, use separate runs
with matching device, pack, variant settings and draw sequence.

1. Set `PS5_RT_CAPTURE_PIPELINES` to a **new absolute file path** in a
   private local directory. Run through the desired draws and exit normally.
   The replay object publishes the archive at teardown without replacing
   existing files. Check that the file was created. This collection run does
   extra compilation work and should be excluded from performance comparisons.
2. Unset the capture variable. Compare a control with both variables unset
   to a run with `PS5_RT_PIPELINE_ARCHIVE` pointing to that trusted archive.
   Keep generated archives local.
3. Compare frame output and pipeline preparation times. With either variable
   set, the `RT_PIPELINES` teardown line counts requests after in-memory
   pipeline reuse and exact driver archive hits. Measure shader
   export and pack validation separately. A pipeline hit still requires a
   valid shader binding and loaded library.

Metal matches the full pipeline descriptor. An absent or incompatible
archive or an unrecorded descriptor falls back to ordinary pipeline creation.
The read path never modifies its input. Run `gpu.realtime.pipeline_archive`
to check the archive round trip, changed fragment and retained byte ownership.

### Retained pack preparation

The application continues to own scheduling. Use `WindowShaderStore::preload`
to start the reader. On the cache owner thread call `drain` and use the
existing `Frame::bind_for_replay` and `WindowShaderStore::restore` APIs.
The loader and foreground lookup share `gpu::VerifiedShaderPacks`.
Its `restore(absolute_directory, pack_sha256)` returns an immutable capture
and the reduced draws with their exact shader keys and imported artifacts.
The input must be a trusted, retained export directory. A failed lookup
does not authorize a binding. Keep the existing export fallback.

The cache retains up to eight verified packs with a 64 MiB budget for
serialized capture and shader payloads. A hit rechecks capture and import
dependency contents. Storage-proof packs always go through the importer.
A projected pack of at most 32 draws can populate additional exact entries
only when their markers name that same verified pack and the entries fit
without eviction. A retained pack cannot authorize arbitrary range aliases.

For private validation, pass `--measure /absolute/path/to/projection` to
`window_shader_store_test`. It creates a temporary marker index and prints
a CSV row with sequence, draw count, first restore, median and p95 retained
restore into an empty draw cache, then median and p95 resident binding.
Times are microseconds for the full projection including draw validation.
The two repeat series each have 21 samples. The first restore reads an
existing export and does not measure guest translation or Metal compilation.
