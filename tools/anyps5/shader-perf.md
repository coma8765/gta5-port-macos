# Shader preparation regression

Run this suite before and after changing the compiler, persistent cache,
binding or pipeline code. The checked-in baseline contains measurements and
SHA-256 fingerprints only. Keep captures, compiler output and game files local.

## Run

Use an Apple Silicon Mac with a working Metal device. Build the project and
the standalone Metal tools from the same revision in Release mode. The
standalone build uses the pinned SPIRV-Cross checkout and libraries described
in [the Metal guide](metal/execution.md). Set the following fields in a local
JSON file. Relative paths resolve from the config file's directory.

```json
{
  "aw_root": "requests/projected",
  "pathless_root": "fixtures",
  "metal_build": "build-metal",
  "spirv_bin": "spirv-tools-build/tools",
  "metal_bin": "Metal.xctoolchain/usr/bin",
  "first_draw": "first-draw-build/first_draw"
}
```

The optional `first_draw` field selects the [pinned exporter](README.md#first-draw-compiler-bridge)
for a separate guest export measurement. Omit it to use the retained exports
alone. Run the generated contract tests with
`python3 -B tools/anyps5/test_shader_perf.py` without private inputs or Metal.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DPS5_CPU=OFF -DBUILD_TESTING=ON
cmake --build build --target window_shader_store_test aw_projection_probe
cmake --build build-metal --target translate_stage execute_draw
python3 -B tools/anyps5/shader_perf.py local.json --project-build build --report result.json
```

Alternatively configure the project with
`-DPS5_SHADER_PERF_CONFIG=/absolute/path/to/local.json` and run
`ctest --test-dir build -R '^gpu\.shader_perf\.' --output-on-failure`.
The full test runs serially with respect to other CTest jobs and writes
`build/shader-perf.json`. The default `gpu.shader_perf.contract` test checks
the baseline, comparison rules and failure cases without private inputs.

Use `--record --report new-baseline.json` for a new machine or deliberate
rebaseline. This requires a new file and never replaces the repository
baseline. Review fixture identities and timings before adopting a recording.
Use `--baseline new-baseline.json` for subsequent comparisons on that host.
Keep thermal and power conditions comparable and avoid concurrent workloads.

## Private inputs and correctness

- Animal Well uses all 13 directories listed in `shader_perf_aw.AW_DRAWS`
  under `aw_root`. Each contains the projected `frame.ps5s`, the retained
  `export/` and the independent reference `pack/`. The runner checks
  sequence, draw count, capture digest and original pack identity.
  The projections omit gameplay textures and initial attachments. The Metal
  probe draws one synthetic triangle at the recorded first vertex for each
  of the 42 actual vertex/fragment pairs. It checks visibility and a nonuniform
  16×16 RGBA8 target. It compares every byte between the retained and rebuilt
  libraries and repeats the draw using a verified resident binding.
- Pathless uses 457 directories named `pixel-<decimal ID>` under
  `pathless_root`. Each contains `vertex.spv`, `fragment.spv`, the relevant
  `.push` and `.data` sidecars, and the [draw bridge](metal/execution.md)
  resource files such as `fragment.buffer.0` and `fragment.texture.0`.
  An empty `clear-sentinel` file selects the sentinel clear. `expected.bin`
  contains the independent sparse base-zero readback retained from iteration 2.
  Keep these directories immutable and free of extra files. Their identities
  cover every filename and file digest. The probe compares complete readbacks
  byte for byte, including uncovered pixels, signed zeros and NaN payloads.
  It requires an actual archive hit, repeats with fresh resources using
  the resident pair, and also checks the archive recording run.

These are regression comparisons for the supplied inputs. They do not
establish gameplay frame equivalence or coverage of every shader branch.

## Timers and gates

Times are milliseconds. Each case has one cold and one persistent sample.
Resident timing uses 21 lookups per case. Checks and readback are outside
the timers except for the pack and draw validation explicitly listed below.

| Mode | Animal Well request | Pathless pair |
|---|---|---|
| Cold | Fresh compiler instance, no precompiled headers, empty artifact cache. Includes tool identification, SPIR-V to Metal pack and verification, including external tool time. | Fresh process, no supplied archive. Translation, reflection, libraries and render pipeline creation. |
| Persistent | First disk restore and binding from a retained pack in a new process with a populated marker index. | Separate process loading a newly recorded archive. Stage translation still runs. Recording is untimed. |
| Resident | Per-request median and p95 for binding and validating all live draws with populated entries. | Median and p95 of exact prepared-pair lookup within the archive-load process. |

The Animal Well runner calls the [verified worker API](README.md#verified-compiler-worker)
in process. It also rebuilds every request with the same toolchain and a
precompiled standard header in a separate empty artifact directory. This
second run must also have zero artifact hits and match the retained GPU
output. `worker_setup_ms` records the single toolchain and header setup
cost once per suite, repeated in each Animal Well row. `worker_cold_ms`
measures each new shader request after setup. The original `cold_ms` gate
always uses the fully cold path. Baselines that contain worker timings
add a second gate for `worker_cold_ms` with the cold tolerance. The one-time
setup cost is informational.

The two workloads have different timing boundaries. Animal Well starts
the cold timer with exported SPIR-V. Its extra `reverified`
fields time re-admission to an empty draw cache with a verified pack in
memory. Pathless uses three concurrent workers. Cold refers to application
cache state. OS file caches and driver caches remain intact.

### Animal Well phase measurements

Each distribution has `count`, `median`, nearest-rank `p95` and `maximum`.
The suite counts worker setup once, each request mode once per projection
and each resident median and p95 once per projection across 21 lookups.
The per-request `phases_ms` arrays use `cold_` and `worker_` prefixes for
the two fresh builds. Summary fields append `_ms` and pool individual calls
across the same verified requests. The retained pack supplies a third
pipeline control, `retained_pipeline_ms`.

| Measurement | Timed interval |
|---|---|
| `guest_export_ms` | One fresh `first_draw --frame` invocation per projection with `ANYPS5_NO_SHADER_CACHE=1`, including process startup and file I/O. Omission gives `null`. |
| `spirv_translate` | Each successful `translate_stage` call from SPIR-V to Metal source and reflection. |
| `metal_compile` | Each successful `metal -c` invocation producing AIR. |
| `metal_link` | Each successful `metallib` invocation linking a pair. |
| `pipeline` | Each synchronous Metal pipeline creation call in the projection probe, excluding library loading, drawing and readback. |

Guest export must reproduce all retained export filenames and file digests.
Exit 3 is accepted only for matching input diagnostics. Comparison and
readback are outside the phase timers. Compiler calls may overlap and fall
within request time. Never add these intervals together. Use the
[live report](../shader_report.md) for queue delay, handoff, draw blocking
and wait-free frame counts. The offline probe measures no frame waits.

### Comparison

Any missing, duplicate, renamed or changed request, malformed timing,
different output or incompatible hardware/OS profile fails comparison.
The report shows the median, nearest-rank p95 and maximum across cases
for each cohort. The gate compares each cohort's median and p95 for
cold, persistent, resident median and resident p95. A slowdown fails when
it exceeds both 30% and an absolute noise floor of 10 ms cold, 1 ms
persistent or 0.05 ms resident. These initial tolerances are regression
guards. The separate optimization goals of 150 ms cold and 5 ms cached
are not prerequisites for capturing the baseline.
