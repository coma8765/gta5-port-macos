# Scoped library and import analysis

The [analyzer](analyze_imports.py) separates admission failures from deferred
calls and potential plugin dependencies. Like [source inspection](../docs/testing/INSPECTION.md),
it never executes guest code. An optional **Automatic** session can supply a
log of actual requests. Use an authorized application tree and keep all reports
private. Git ignores the default `import-report` directory.

## Run the analyzer

Build from the repository root on macOS with Python 3.9 or newer. The import
target also builds the independent startup inventory probe. This separate
CPU-disabled build is sufficient for offline inspection.

```sh
cmake -S . -B build-imports -DCMAKE_BUILD_TYPE=Release -DPS5_CPU=OFF -DBUILD_TESTING=ON
cmake --build build-imports --target ps5_import_probe --parallel 4
python3 -B tools/analyze_imports.py /path/to/app \
  --build build-imports --all --out /private/tmp/import-report
```

Choose a new report directory on each run. The input may also be a supported
image or the application's `eboot.bin`. Keep the metadata, libraries and
executable together as required by the loader. For split installs, give the
loader the parent directory and check which images it selects.

- Without flags, the tool inspects the selected startup graph and compares the
  binding counts against `ps5_inventory_probe --startup`.
- `--all` also inspects unselected `.prx` and `.sprx` files directly in the root,
  `Media/Plugins`, `Media/Modules` and `sce_module`. The additional scan has its
  own aggregate module read budget. Each file retains its own import namespace.
  The loader plans each `Media/Plugins/*.prx` independently against the startup
  images. Each trial shares a 64 MiB read limit across its plugin and dependencies.
- `--trace` includes `--all` and requires a single directory of plain ELF images
  and Python Capstone 5. It scans executable segments for potential direct
  transfers through import slots or PLT stubs and a common x86-64 IL2CPP lookup
  descriptor. This optional pass also scans bytes outside the static compiler's
  discovered paths. It can find unreachable code, mistake data for a call, or
  miss other code shapes and register-indirect calls. Keep the tree unchanged
  between the loader and reference scans.
- `--stubs DIR` reads local ps5rs by-library dictionaries. `--names imports.csv`
  reuses earlier labels. Conflicting names remain blank. Neither option can
  authorize a binding.

## Compare import reports

Keep a separate private baseline for each application and content version.
Use the same source layout and lookup policy on both revisions. Compare
two saved reports with Python alone, or inspect the application again
against the earlier report.

```sh
python3 -B tools/analyze_imports.py /private/tmp/current/report.json \
  --against /private/tmp/baseline/report.json --fail-on-regression \
  --out /private/tmp/import-diff

python3 -B tools/analyze_imports.py /path/to/app --build build-imports \
  --against /private/tmp/baseline --fail-on-regression \
  --out /private/tmp/checked
```

A report directory also works in place of either JSON file. Saved comparisons
write `comparison.json` and `comparison.md`. A fresh scan includes the
`comparison` object in `report.json` and a section in `report.md`.
Follow the one-based `before` and `after` data rows in the named CSV,
or subtract one to index the corresponding JSON array. Lookup rows refer
to `lookup_evidence.events`. Differences omit application paths, names and
raw event values. The full reports remain private.

- Both inventories must be complete scoped reports. Shared title IDs and
  application labels must agree and entry requests must overlap. With no
  shared metadata, the complete set of entry requests must match. Older
  reports with identical requests can be indistinguishable. Verify which
  build produced each baseline.
- Startup slots match on importer, dependency, module, library, NID,
  kind, ABI, both version words, symbol index and eager or lazy timing.
  Repeated slots count separately. A new deferred, rejected or unresolved
  slot counts even if another gap closed. A working binding becoming
  terminal, a provider contradicting the selected image or runtime, and
  a qualified dependency becoming missing or unqualified also count.
  A qualified replacement can change provider without losing coverage.
  Inspect the current bundled provider decisions for rejection reasons.
- Required calls match on importer, operation, module path and symbol.
  A prior success with no known failure followed by a confirmed required
  failure counts. Confirmed fallback is a change. Missing observations
  and incomplete fallback evidence leave the outcome unknown. Static
  plugin candidates and optional misses cannot establish failures.
- Without `--fail-on-regression`, comparison is advisory. With it, new
  regressions return **3** after writing the results. Otherwise the normal
  status applies. A completed inspection returns **0** unless it has
  required lookup failures, which still return **1** even if pre-existing.
  Invalid or incompatible inputs and incomplete scans return **1**.
  Using the strict flag without `--against` returns **2**.

## Compare one bounded session with static descriptors

Use the [static Release build](../README.md#build-and-test) and its Python
environment for this step. Set `APP` to a single application directory with
readable ELF files. Keep the tree and checkout unchanged between runs.
The [prebuild helper](arm_prebuild.py) prepares the signed ARM64 worker.
`PS5_IMPORT_REPORT=lookups` records completed operations on stderr.
Run the analyzer separately after the worker exits. A guest stop can produce
a nonzero exit even when the log is usable.

```sh
BUILD=build
cmake --build "$BUILD" --parallel 4 --target ps5_import_probe ps5_live ps5run
umask 077
scratch=$(mktemp -d) &&
  PS5_IMPORT_REPORT=lookups python3 -B tools/arm_prebuild.py \
    --source "${APP:?set APP}" --build-dir "$BUILD" --launch --auto \
    --scoped-seconds 20 > "$scratch/session.json" 2> "$scratch/guest.log"
```

```sh
python3 -B tools/analyze_imports.py "$APP" --build "$BUILD" \
  --lookup-events "$scratch/guest.log" --out "$scratch/report"
```

`--lookup-events` implies `--trace`. Each `PLUGIN_LOOKUP` line records the
request event, completion sequence, thread, caller image and return offset,
module, handle, requested symbol, provider, outcome and guest result. A
failed operation has no selected provider. The worker emits at most 4,096
completions and a truncation marker. The reader accepts one log up to 64 MiB.
Trace files are local observations. A run that stopped before the loader was
called has no evidence about plugin requirements.

`lookup_events.csv` records these calls. `lookup_observations.csv` links the
candidate groups to completion numbers and summarizes the last matching
resolve or load. Compare the importer and path exactly after removing
`/app0/`. A short library name may match a unique observed basename or PRX
stem. Multiple matches remain ambiguous. Loading a library provides no
evidence that any particular export ran. A match in a different library
never creates a provider alias.

By default each requirement is unknown. If guest control flow establishes
requirements or fallback order, pass `--lookup-policy FILE` with a local
JSON array of rules, up to 1 MiB. The following rules describe generated
fixtures used by `runtime.lookup_evidence`.

```json
[
  {"importer":"eboot.bin","module":"Media/Plugins/missing.prx","required":false,
   "fallback":["Media/Plugins/guest.prx"]},
  {"importer":"eboot.bin","module":"Media/Plugins/guest.prx","symbol":"optionalHook","required":false},
  {"importer":"eboot.bin","module":"Media/Plugins/required.prx","required":true}
]
```

Omit `symbol` to classify a module load. A fallback must follow the listed
order in consecutive operations on the same thread with the same importer,
operation and symbol. A truncated sequence can leave recovery unknown.
Unobserved descriptors, optional misses and recovered failures never block
the report. A required failure without recovery returns exit code 1 and
appears in `lookup_evidence.required_failures`. Policy only affects analysis.
The guest controls whether a failed request stops execution.

## Read the results

Start with `report.md`. In `report.json`, check `inventory_complete` before
using startup counts. The startup probe records admission separately from the
inventory. Exit code 0 means the requested inspection completed with no
observed required lookup failure, even when startup is blocked. Incomplete
scans return a nonzero status. If a plugin
cannot be inspected, check `additional_complete` and `scan_warnings` before
using any additional totals.

- `dependencies.csv` and `providers.csv` summarize selected dependencies.
  A runtime provider can satisfy a dependency without a file on disk.
- `bundled_providers.csv` records the loader's decision and reason for each
  evaluated support PRX. The root is `startup` or the plugin path. The importer
  names the immediate requester, including a transitive dependency. Imports and
  eager imports count symbol indices in the candidate before deduplication.
  Declined providers add no bindings to the plan.
- With `--all`, `plugin_plans.csv` gives each plugin's planning status, blocker
  count and first blocker. A planned plugin still requires runtime mapping and
  initialization. Plugin trials leave the startup totals unchanged.
- `imports.csv` preserves individual slots. `unresolved_imports.csv` groups
  deferred and failed bindings by status, dependency, module, library, NID,
  kind, ABI and versions. A deferred function can still fail if called.
- `additional_dependencies.csv` reports candidate availability by filename.
  `additional_imports.csv` compares complete identities against catalog and
  bundled exports. A file match alone says nothing about mapping, initialization
  or transitive dependencies. The JSON counts each new identity once, processing
  startup first, application candidates next and support libraries last.
- `references.csv` counts transfer patterns per imported symbol.
  `lookups.csv` groups candidate dynamic lookups by importer and name. A name
  match compares the requested library stem and native function identifier.
  Matches in another library require independent qualification. Keep these
  counts separate from relocation totals. Raw identifiers are preserved in JSON.

## Generated regression checks

The CPU-disabled build above can check the merged overlay and the full
import report using generated files. The graphs include a missing TLS
resolver, a mapping collision after resolution, and a bundled provider
whose eager dependency is missing. The duplicate and optional imports
check that a repeated symbol contributes once to its identity group.

```sh
cmake --build build-imports --target ps5_import_probe scoped_validation_fixture content_overlay_test
ctest --test-dir build-imports --output-on-failure --no-tests=error \
  -R '^(content\.overlay|runtime\.(analyze_imports|inventory|import_lookups))$'
```

In the static Release build, compare the interactive and scoped catalogs
and exercise generated guests. The [lookup test](../tests/runtime/lookup_evidence.py)
checks the policy above. It and the [service fixtures](../tests/runtime/native_service_fixture.py)
use `--execute-session --native-arm64` for bounded diagnostics. Use Automatic
for game launches. These checks cover dispatch, rejected graphics packets,
terminal calls, offline HTTP, module initialization and rollback.

```sh
BUILD=build
cmake --build "$BUILD" --parallel 4 --target ps5_live ps5run ps5_import_probe \
  scoped_validation_fixture progression_batch_test \
  scoped_network_platform_test scoped_network_test
ctest --test-dir "$BUILD" --parallel 1 --output-on-failure --no-tests=error \
  -R '^(runtime\.(paired_imports|lookup_evidence|scoped_(libc|http|imports)_live)|services\.scoped_network(_platform)?)$'
```

For local comparisons, record the checkout, selected layout, and first
observed runtime result separately from the import report. Historical title
counts are useful for comparison. A reduction in deferred calls is expected
when a new provider qualifies. A failed scan has no complete count to compare.
