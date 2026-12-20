# Shared runtime migration

This is the first implementation of the [unification plan](PLAN.md). The two generated native guests exercise startup and service return. The two commercial titles still need a shared route to interactive play.

## Reproduce the static comparison

Build `ps5_inventory_probe` with the macOS runtime enabled. Supply a supported image or an application directory containing the matching executable and metadata.

```sh
python3 -B tools/inventory_compare.py --probe build/ps5_inventory_probe "$SOURCE"
```

Keep the source unchanged while the probe runs. It compares bare preflight, the exact realtime headless-audio registry, and the subset of that registry requested by the application. A missing dependency, duplicate candidate or wrong ABI still blocks selection. The live compatibility launcher retains exact matching.

The report separates raw entry relocation counts from binding decisions across mapped modules. A successful inspection can report a blocked launch. Null decision counts mean planning stopped early. No static result establishes GPU completion, presentation or input.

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

The Pathless entry has 708,204 ordinary RELA records plus 1,636 PLT records. The aggregate inspection fits the bounded scan. Executable planning stops at `invalid_rela` because one table exceeds 65,536 entries. There is also a separate 262,144-record metadata budget. The next loader change should process relative writes in bounded batches with duplicate-target, writable-range, arithmetic and rollback checks. Raising one limit alone leaves the aggregate budget and report size unresolved.

Keep all local paths, game data, shader artifacts, captures and logs outside the repository.
