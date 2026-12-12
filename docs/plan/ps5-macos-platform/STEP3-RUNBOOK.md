# Run Step 3 with one lead and three agents

**Goal** — Make the loader explain which provider can satisfy each import and which bytes each relocation would write. Keep private input read-only. A blocked startup with complete, accurate evidence is a valid result.

This is the loader and dependency step in [PLAN.md](PLAN.md). The [four workstreams](PROCESS.md) describe the larger batch through Step 6. This run uses the available agents for Step 3 alone. Fixture C, service dispatch and shader translation can proceed separately once their interfaces are agreed.

## 1. Start the lead

After approving this plan, give the lead this prompt.

```text
Orchestrate Step 3 using SKILL.md and docs/plan/ps5-macos-platform/STEP3-RUNBOOK.md.
Pin one base commit and reproduce the seven baseline tests. Delegate the contract
change first. Review it and give all three agents the same contract commit.
Run resolver, fixtures and reporting concurrently in isolated worktrees.
Inspect each diff, combine the exact reviewed commits, then run the release checks.
Keep private input with the integration owner. Execute generated guests only.
Open one integration PR against master with the results and remaining blockers.
Stop before merging. Report any check that failed, was skipped or was unavailable.
```

The lead records the approved plan revision and the full implementation base SHA from `origin/master`. Check that the base includes [PR #8](https://github.com/coma8765/gta5-port-macos/pull/8). Create the branch `step3/integration` in a separate worktree at that SHA. Run the focused checks below before editing. If the baseline fails, isolate the existing failure before attributing it to a worker.

## 2. Agree on the contract before branching

The lead delegates one small change through the `codex` MCP tool. The contract task owns `include/ps5/loader.hpp`, `src/loader/internal.hpp` and the matching signature and call-site migrations in `src/loader/{mapping,linker}.cpp` and `tests/loader/plan.cpp`. End this task before handing those files to workers.

- Preserve the two-argument `plan(entry, reader)` call. Replace the name-to-address service map with typed offers. Specify how a synthetic caller supplies a requirement for an individual import. Distinguish module, identifier, ABI, version, function or data kind, provider source and guest address. Allow multiple offers for one identifier. Keep host callbacks out of the loader.
- Keep existing binding fields. Carry the signed addend, required and selected identity, decision and missing evidence through to the report. Agree on field names, explicit unknown values, stable reason codes and one example each for a successful, ambiguous and deferred lookup.
- Preserve unversioned ELF lookup and the existing synthetic service test. Missing evidence for a required qualifier must prevent a match. Do not infer a provider from a filename, invent a version or expose an unchecked service fallback.

Review the contract diff and rerun all seven checks. Record the passing commit as `CONTRACT`. If the interface needs to change later, the lead updates it once and has affected workers retest against the new commit.

## 3. Dispatch three tasks together

Create each branch directly from `CONTRACT`. Give each worker its own worktree, temporary directory, build directory and read-only tool inputs as described in [PROCESS.md](PROCESS.md). Send each worker its row below, the contract examples, the focused checks and this common instruction.

> Follow SKILL.md. Stay inside the assigned files. Use generated inputs only. Return your commit SHA, changed files, test commands, pass and skip counts, failing examples and any dependency on another worker. Send shared-interface requests to the lead. Leave integration and publishing to the lead.

| Branch | Exclusive write scope | Assignment and evidence |
| --- | --- | --- |
| `step3/resolver` | `src/loader/mapping.cpp`, `src/loader/linker.cpp` | Match typed providers deterministically. Reject ambiguity, incompatible data and calls, and unsupported requirements. Preserve ELF lookup order, eager and deferred failures, and bounds on each destination. Handle full-width type-1 values independently of address checks. |
| `step3/fixtures` | `tests/loader/plan.cpp`, `tests/loader/plan.py` | Derive expected values independently. Test two providers with one identifier in both orders. Vary one qualifier at a time. Cover missing and present weak symbols with −3, 0 and +3, strong misses and bad targets. Check the actual eight bytes written. Preserve the shared `make_calls` helper. |
| `step3/reporting` | `src/runtime/preflight.cpp`, `tests/integration/preflight.py`, `tests/integration/callable.py` | Extend the JSON with one decision per relocation, including failures. Test parity across directory and image sources, a rejected callable and two writes sharing one symbol. Preserve existing keys, stable order, report size limits and `executed: false`. |

The lead retains headers, build files, shared fixture generation and all other paths. The fixture agent should demonstrate the missing weak symbol with addend −3 against the contract commit. The expected type-1 value is `0xfffffffffffffffd`. Record the failing assertion and rerun it with the resolver. A worker can return a reproducer that depends on another branch. The combined result must pass.

## 4. Run focused checks in each worktree

Use the [build prerequisites](../../../README.md). Run from each branch root in a fresh shell.

```sh
set -e
B="$(mktemp -d "${TMPDIR:-/tmp}/ps5-step3.XXXXXXXX")"
echo "Build directory is $B"
cmake -S . -B "$B" -DCMAKE_BUILD_TYPE=Release -DPS5_CPU=OFF
cmake --build "$B" --parallel 2
focus='^(fixture_digests|loader|loader_plan|dependency_relocation|truncated_wrapper|runtime[.](preflight|callable))$'
ctest --test-dir "$B" -N -R "$focus"
ctest --test-dir "$B" --no-tests=error --output-on-failure -R "$focus"
```

Expect all seven named tests to be present. On the baseline and the combined revision, require all seven to pass without skips. For the combined revision, also run `ctest --test-dir "$B" --no-tests=error --output-on-failure` in the same shell.

## 5. Integrate and decide

1. Review every diff against `CONTRACT`. Check file ownership, new files and test expectations. Combine the reviewed resolver and fixture commits in the integration worktree. Run the focused checks. Add reporting and repeat. Verify each successful write in test memory, unchanged rejection ordering and no unapproved paths in the combined diff.
2. Run the full CPU-disabled suite in the final focused build. Then run a fresh CPU-enabled Release build using the [README](../../../README.md) commands. Confirm `synthetic_startup` and `runtime.session` are registered and pass, including raw and mapped A → B → A. A missing Unicorn installation can omit tests. Report missing and skipped checks separately.
3. The lead alone can run the optional private regression below. Use the absolute local image path in `SOURCE` and a separate temporary build. Keep the report and input outside Git.

```sh
set -e
: "${SOURCE:?Set SOURCE to the absolute path of the local image}"
P="$(mktemp -d "${TMPDIR:-/tmp}/ps5-step3-private.XXXXXXXX")"
cmake -S . -B "$P" -DCMAKE_BUILD_TYPE=Release -DPS5_CPU=OFF -DPS5_PRIVATE_IMAGE="$SOURCE"
cmake --build "$P" --parallel 2
ctest --test-dir "$P" -N -L private
ctest --test-dir "$P" --no-tests=error --output-on-failure -L private
"$P/ps5run" check "$SOURCE" --json > "$P/preflight.json"
cmake -S . -B "$P" -UPS5_PRIVATE_IMAGE
```

Require four private checks, unchanged input hash, `executed: false` and `backend_unqualified`. Account for 17 direct dependencies and 3,223 main relocations. Preserve 2,812 planned relative writes, five unresolved startup writes across four names and 406 deferred calls. Investigate any count change before accepting it. If the image is unavailable, mark private verification pending.

**Handoff** — Open a single Step 3 PR with the base, contract and worker SHAs, before/after regression evidence, test counts and outstanding blockers. List what is still unknown for each of the five startup writes. Share only sanitized evidence. After review, Steps 4 and 5 can consume the typed binding contract for the synthetic read service. Private execution remains gated by [Step 4](PLAN.md#step-4--integrate-the-selected-cpu-path-and-session-lifecycle).
