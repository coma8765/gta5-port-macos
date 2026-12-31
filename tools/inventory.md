# VideoOut service inventory

For a per-application report on startup bindings, unselected PRX files and
potential dynamic lookups, use the [scoped import analyzer](analyze_imports.md).

Run the generated tests with `python3 -B tests/inventory.py`. For a private probe, use an
authorized source, a clean build of the stated revision and a fresh output
directory outside Git. Keep inputs, observations,
reports and hashes local.

```sh
python3 -B tools/inventory.py --probe build/ps5_inventory_probe \
  --image "$SOURCE" --revision "$(git rev-parse HEAD)" --output "$PRIVATE/scan1"
```

The tool hashes the source before and after probing. It accepts a static
check with only the backend qualification blocker. The pinned probe requires
406 lazy slots, including 396 distinct deferred identities and the ten
expected bound slots. Eight bindings have reviewed callable paths in this
profile. Two libc slots have diagnostic traps for eager backing. Deferred
imports keep the loader's stop-before-use policy. The inventory does not
install handlers, execute the guest or change startup modes.

To process a stored VideoOut preflight or a generated subset, replace
`--probe ... --image ...` with `--report FILE --digest SHA256`. This trusts
the supplied source digest and profile and omits pinned count checks.

* `inventory.json` groups slots under qualified identities. Every importer
  keeps its raw symbol and target address. Local suffixes are checked against
  native import tags before grouping. Unknown names remain null. A version or
  ABI outside the profile receives a flag. An inconsistent provider, missing
  qualifier or competing registration fails the scan.
* `inventory.csv` has one row per lazy slot grouped by native module.
* `--previous PATH/inventory.json` adds signed per-family count changes
  for the same source and profile.
* `--observations FILE` adds separately collected call evidence. Supply a
  JSON object with matching `revision`, `source_sha256`, `profile`, and two
  arrays. Each `calls` record contains the complete registry `identity`
  object, `observed_calls` and `verified_returns`. Use only verified guest
  returns from the bounded run. Put unreconciled discoveries in `dynamic`.
  These records pass through separately and contribute nothing to coverage.
  Without observations both event counts are zero.

## Interactive and scoped coverage

The [service inventory](../docs/testing/animal-well-services.csv) records
406 main executable function imports for Animal Well version 01.000.011
after #866. The [provider regression](../tests/provider_inventories.py)
checks the bindings recorded there. The [import analyzer](analyze_imports.py)
uses the same file for labels. See [import evidence](../docs/testing/IMPORTS.md)
for how to check a binding. The recorded interactive profile bound all 406 imports.
Filter on `interactive_bound=0` to detect future gaps. A bound slot means the loader selected a provider.
A provider may support only specific arguments, callers or execution phases.
An offline provider may return a limited result. A terminal handler stops
execution. Check the action column before prioritizing error and exit paths.

Primary indicates a base profile binding. Local, adapted and offline come
from the progression registry. Scoped and fallback identify extra routes
in the scoped profile. Both plans use the shared catalog with the capabilities of each runtime.
An apostrophe protects NIDs beginning with a sign in spreadsheet applications.

### Interactive limits and test coverage

The 20 imports added in #866 have synthetic dispatch coverage. The gameplay
run checks compatibility. Static references and progress through gameplay
do not establish that any of these 20 paths ran in the game.

* The interactive mutex registry accepts its own unlocked handles.
  Detach schedules a parked worker to retirement before resuming the
  caller on the serialized launcher. There is no concurrent background
  execution. Invalid or retired thread handles return `_Thrd_error` (4).
* AGC event registration uses the session's kernel queues. Registration
  alone never signals completion. Auxiliary submissions validate all buffers
  before publishing ordered writes and signaling a final interrupt.
  They accept NOP, restricted RELEASE_MEM and the WRITE_DATA pattern
  emitted by MemsetExclusive. Unsupported draw and compute packets stop
  the call. The existing interactive frame submission path is unchanged.
* MemsetExclusive encodes whole 16-byte blocks up to 65,520 bytes.
  Flat CX defaults use the measured version 13 table with zero-filled gaps.
  Shader fusion requires registered halves in readable GPU mappings.
  Interpolant updates use the split half-precision mapping rules.
* The seven terminal imports report the guest return PC. Fatal calls
  fault without returning. Exit and return from main stop the guest with
  a signed status. Guest exception unwinding and exit callbacks are
  outside this profile.

### Regeneration

After the inventory scan above, build the optional read-only probe with
Capstone 5. The example uses the macOS Homebrew prefix and the existing
build tree. Point STUBS at the local ps5rs `data/stubs/by_library` directory
(revision `6122a08e` for this snapshot).

```sh
cap=$(brew --prefix capstone)
c++ -std=c++20 -O1 -Isrc -Iinclude -Iexperiments/live -Iexperiments/gpu \
  -Iexperiments -I. -I"$cap/include" tools/service_sites.cpp \
  build/libps5_content.a build/libps5_loader.a -L"$cap/lib" -lcapstone -lz \
  -o "$PRIVATE/sites"
"$PRIVATE/sites" "$SOURCE" > "$PRIVATE/edges.csv"
python3 -B tools/service_coverage.py --inventory "$PRIVATE/scan1/inventory.csv" \
  --edges "$PRIVATE/edges.csv" --stubs "$STUBS" --output "$PRIVATE/csv"
python3 -B tests/service_coverage.py
```

The linear x86-64 scan counts direct calls and jumps to RIP-relative import
thunks and direct calls through slots. The thunk itself is excluded. Dead
code or embedded data can appear as instructions. Register-indirect calls,
additional wrapper layers and calls inside dependencies can escape the scan.
A zero count leaves usage unknown.

The generator splits the combined CSV into implemented-services.csv and
services-to-add.csv. Keep service-sites.csv and service-trace.csv private.
Optional `--trace` reads a historical TRACE_MS log, summing recorded calls by
qualified symbol. Optional `--checkpoint` reads a guest.json exit and matches
its symbol and return PC to a single call. Blank fields mean no evidence in
that input. Verify the provenance of both inputs before combining runs.
