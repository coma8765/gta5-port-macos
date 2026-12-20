# Shared runtime migration

This is the first implementation of the [unification plan](PLAN.md). The two generated native guests exercise startup and service return. The two commercial titles still need a shared route to interactive play.

## Reproduce the static comparison

Build `ps5_inventory_probe` with the macOS runtime enabled. Supply a supported image or an application directory containing the matching executable and metadata.

```sh
python3 -B tools/inventory_compare.py --probe build/ps5_inventory_probe "$SOURCE"
```

Keep the source unchanged while the probe runs. It compares bare preflight, the exact realtime headless-audio registry, and the subset of that registry requested by the application. A missing dependency, duplicate candidate or wrong ABI still blocks selection. The live compatibility launcher retains exact matching.

The report separates raw entry relocation counts from binding decisions across mapped modules. For large ordinary tables, add `compact_relative_count` to the sum of decision counts to account for every planned record. Compact entries have no individual binding decision and the count does not prove execution.

The `native_imports` diagnostic counts referenced undefined symbol indices once each. It resolves the library and module IDs in scoped names independently, including single-character IDs beyond A–Z. It compares dependency, module, library, version words, ABI, symbol identifier and kind. An exact catalog match supplies no binding authority. A missing identifier and a known identifier with incompatible metadata are reported separately.

A successful inspection can report a blocked launch. Null decision counts mean planning stopped early. No static result establishes GPU completion, presentation or input.

## What works and what remains

| Stage | Implemented and exercised | Remaining acceptance work |
|---|---|---|
| U0 | Compare link decisions and count large relocation tables without materializing every write. Read executable modules in chunks of at most 64 MiB within a 256 MiB preflight budget. | Complete the inventory of fixed launch and shader assumptions. |
| U1 | Validate initializer ownership and ordering. Two generated layouts call the same native service, return into guest code and execute guest-owned initialization once. | Remove the single-module and fixed entry-prefix assumptions from shared native startup. |
| U2 | Generated guest workers signal, resume, join and cancel through shared session operations. Fresh sessions start independently. | Connect general imported thread creation and remove recorded call-site requirements. |
| U3 | Check generic flip requests against registration. Exercise third-slot and offscreen writer selection, stale registrations and alias rejection. | Carry authoritative registration through the versioned worker channel. Render the selected writer even when another attachment is last. Qualify compute-only and clear-only submissions. |
| U4 | With `--experimental-realtime DIR --shader-requests NEW_DIR` an absent index can use an external compiler. The request directory must be fresh. Malformed indexes still fail. | Supply the compiler process, test cold and warm parity across games, and resolve guest-address reuse and the lighting workaround. |
| U5 | Interactive input is neutral on cancellation. Only explicit `--realtime-gameplay` uses the Animal Well menu hashes and scripted Cross input. | Prove visible interactive restarts on the shared UI. |
| U6–U7 | The previous compatibility path and its golden hashes remain available. | Remove the remaining title assumptions and run the full cold, warm and A → B → A checks. |

## Second-title blocker

The Pathless entry has 708,204 ordinary RELA records plus 1,636 PLT records. Planning now stores 701,575 relative writes separately and retains 8,265 individual decisions. The executable planner still rejects those decisions at native import qualification (`invalid_native_tags`). It currently expects one module and one library per dependency and only supports uppercase single-letter IDs.

The static headless-audio profile finds 112 exact matches and 1,552 missing identifiers among 1,664 referenced undefined symbols across 51 dependencies and 54 libraries. These are unique symbol indices, so repeated uses count once. Animal Well provides a control with 138 exact and 270 missing across 408 referenced symbols. Its launch report still records 141 bound slots, 270 deferred calls and 2,812 relative writes.

The `eager` count includes any symbol used outside lazy PLT jump slots. A symbol used in both tables counts once as eager. The Pathless has 32 eager symbols, of which 30 lack an exact provider (`eager_unmatched`). All four eager Animal Well symbols match. The remaining missing symbols are PLT-only candidates and still require qualification before deferral.

Next, identify the providers for the eager imports. Extend executable qualification only for unambiguous dependency and library pairs with exact providers. Keep conflicting guest modules, version mismatches and unavailable startup providers as blockers.

Ordinary tables above 65,536 entries use sorted relative targets. Combined ordinary and PLT scans are limited to 1,048,576 records per image. The same limit applies to compact targets across all images. Individual metadata still has a 262,144-record budget. Generated startup checks target spans and conflicts, snapshots original compact bytes and restores committed compact batches if a compact store fails.

Keep all local paths, game data, shader artifacts, captures and logs outside the repository.
