#!/bin/bash
# Run from the checked-out source directory. CTest ignores unknown names.
set -euo pipefail
build=$1
ctest --test-dir "$build" --show-only=json-v1 | jq -r '.tests[].name' > "$build/registered.txt"
if grep -Fxv -f "$build/registered.txt" .github/macos-standard.txt; then
  echo 'Missing expected tests'
  exit 1
fi
grep -E '^(cpu[._]|runtime[.]|services[.]|ps5_(rosetta|unicorn)_smoke$|synthetic_startup$|integration[.])' "$build/registered.txt" > "$build/execution.txt"
for test in cpu.fex_vectors cpu.fex_fallback ps5_unicorn_smoke synthetic_startup runtime.startup runtime.session; do
  grep -Fx "$test" "$build/execution.txt"
done
sort -u .github/macos-standard.txt "$build/execution.txt" > "$build/selected.txt"
