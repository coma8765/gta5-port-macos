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
