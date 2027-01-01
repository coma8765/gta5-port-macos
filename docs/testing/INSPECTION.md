# Inspect a source before launch

From the [static Release build](../../README.md#build-and-test), run the
read-only tools against the generated fixtures first.

```sh
build/ps5run inspect build/fixtures/A --json
build/ps5run check build/fixtures/B --json
```

Replace the fixture path with an authorized package or directory to examine
another application. Both commands return `executed=false`. The
[CLI](../../src/cli/main.cpp) can return success for a completed report
whose launch status is blocked.

| Report | What to look for |
| --- | --- |
| `inspect` | The descriptor identifies the source and entry. On macOS the picker normally pins `executable_sha256`. A changed executable requires a fresh selection. |
| `check` | At `last_stage=static_check`, read `reason` and the full `blockers` list. The [planner](../../src/runtime/preflight.cpp) always adds `backend_unqualified` because this check never starts a CPU session. |
| `status=fail` | Inspect the last completed stage and the reported failure reason before trying execution. |

For `ps5_inventory_probe --startup` and `--mappings`, check source access
before investigating imports. `source_io` can mean the selected folder
is unavailable. `read_failed` means a read failed or ended early.
`source_changed` means the snapshot no longer matches the selection.
Check that the original source is readable and stable, then repeat
inspection. Unknown errors still report `startup_inventory_unavailable`.

## Follow a binding

1. Find the importing module and its relocation in `bindings`. The `target`
   field holds the guest destination. On overflow, `target` is null and
   `offset` preserves the original offset.
2. Use `startup_writes` and `deferred_calls` as zero-based indices into
   `bindings`. A deferred call may still block when reached.
3. For a compact record, resolve `diagnostic` through `diagnostics`.
   Look up `required` and `selected` in `required_identities` and
   `selected_providers` when present. Index zero is valid in each table.
   Read the signed `addend` from the binding first, then the diagnostic.
   In compact reports, each required identity’s `evidence` indexes `provenance`.
4. Read `reason`. If `missing_evidence` is non-null, use it as an index
   into `evidence_sets`.
   The [linker](../../src/loader/linker.cpp) checks import identity and
   provider compatibility. A matching filename alone cannot establish a binding.

For more detail, use the [offline import analyzer](../../tools/analyze_imports.md).
Then test the shared execution path with a [generated worker](README.md#check-a-generated-static-worker).
Keep application reports private.

For a second application, use the same build to compare entry points,
load ranges, relocations, dependencies, initializers and thread-local
storage requirements. Group unresolved identities by library and version.
Record the first concrete blocker separately from `backend_unqualified`.
Reproduce it with a generated guest, then recheck both applications.

## Check which files the loader sees

Pass the parent directory for a split install or update. Check the
[content reader](../../src/content/directory.cpp) before diagnosing a missing
module as a service problem.

| Layout | Source of the selected files |
| --- | --- |
| Flat application | The root contains the entry and metadata. |
| Split `app0/` and `source/` | `source/` supplies `eboot.bin` and `sce_module/`. `app0/` supplies metadata, assets and visible application library names. For a matching `.prx` in `Media/Modules` or `Media/Plugins`, `source/` supplies its bytes. |
| [Base and patch](../user_interface/README.md#inspect-and-launch-a-source) | The patch wins on identical paths. Directories merge, but a patch file hides the original subtree. Check for ambiguous pairs and conflicting title IDs. |

To test these layouts, package parity and relocation planning with generated
inputs, expect four tests from the following commands.

```sh
cmake --build build --parallel 4 --target \
  content_split_test content_overlay_test content_parity loader_plan_test
ctest --test-dir build --parallel 4 --no-tests=error --output-on-failure \
  -R '^(content[.](split|overlay)|content_parity|loader_plan)$'
```

## Distinguish a startup write from a later call

An eager relocation can block startup before guest execution. An unresolved
PLT jump slot can be deferred when the module permits lazy binding. A
successful startup check leaves the behavior of deferred calls open.

For an offline inventory, build `ps5_inventory_probe`. Set
`PS5_IMPORT_REPORT=1` for its `--startup` inspection to emit `IMPORT` rows
on stderr. Use `PS5_IMPORT_REPORT=providers` to append the selected guest
address, or zero when absent. The [inventory code](../../experiments/live/startup_inventory.hpp)
reports the symbol index, dependency, library, NID, type, binding state and
two version words. The JSON result stays on stdout. Keep both streams private.

Follow [an import through service dispatch](IMPORTS.md) to check the ABI and
compare the inventory with the first observed call.
