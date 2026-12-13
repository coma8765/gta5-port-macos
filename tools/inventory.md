# VideoOut service inventory

Run the generated tests with `python3 -B tests/inventory.py`. Only the
integration owner runs the private probe. Use a clean build of the stated
revision and a fresh output directory outside Git. Keep inputs, observations,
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
