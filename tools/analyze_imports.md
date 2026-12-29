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

## Read the results

Start with `report.md`. In `report.json`, check `inventory_complete` before
using startup counts. The startup probe records admission separately from the
inventory. Exit code 0 means the requested inspection completed, even when
startup is blocked. Incomplete scans return a nonzero status. If a plugin
cannot be inspected, check `additional_complete` and `scan_warnings` before
using any additional totals.

- `dependencies.csv` and `providers.csv` summarize selected dependencies.
  A runtime provider can satisfy a dependency without a file on disk.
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

Run the generated regression without game files.

```sh
cmake --build build-imports --target ps5_import_probe scoped_validation_fixture
ctest --test-dir build-imports -R '^runtime\.analyze_imports$' --output-on-failure
```
