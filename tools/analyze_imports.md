# Scoped library and import analysis

Use this offline check to separate admission failures from deferred calls and
potential plugin dependencies. It does not execute guest code. Use an authorized
application tree and keep all reports private. The default `import-report`
directory is ignored by Git.

## Run the analyzer

Build from the repository root on macOS with Python 3.9 or newer. The import
target also builds the independent startup inventory probe.

```sh
cmake -S . -B build-imports -DCMAKE_BUILD_TYPE=Release -DPS5_CPU=OFF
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

## Compare one bounded session with static descriptors

Set `PS5_IMPORT_REPORT=lookups` on a local scoped worker to record completed
loads, symbol requests and unloads on stderr. Keep the log, report and any
lookup policy private. Use the same application tree and revision for both
steps. For example, with an existing native ARM64 build and an authorized
local application, run the following commands separately. A guest stop can
produce a nonzero worker exit even when the log is usable.

```sh
umask 077
scratch=$(mktemp -d)
PS5_IMPORT_REPORT=lookups python3 -B tools/arm_prebuild.py \
  --source "$APP" --build-dir "$BUILD" --launch --execute-session \
  --native-arm64 --scoped-seconds 20 2>"$scratch/guest.log"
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

In a Release build configured for static ARM64 launch, compare the interactive
and scoped catalogs and exercise generated guests. These checks cover successful
dispatch, rejected graphics packets, terminal calls, offline HTTP, module
initialization and rollback. They use no external accounts or game files.

```sh
cmake --build "$BUILD" --target ps5_live scoped_validation_fixture progression_batch_test \
  scoped_network_platform_test scoped_network_test
ctest --test-dir "$BUILD" --output-on-failure --no-tests=error \
  -R '^(runtime\.(paired_imports|scoped_(libc|http|imports)_live)|services\.scoped_network(_platform)?)$'
```

For local comparisons, record the checkout, selected layout, and first
observed runtime result separately from the import report. Historical title
counts are useful for comparison. A reduction in deferred calls is expected
when a new provider qualifies. A failed scan has no complete count to compare.
