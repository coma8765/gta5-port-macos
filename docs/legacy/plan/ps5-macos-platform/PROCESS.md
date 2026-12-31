# Isolated implementation and review

> **Archived coordination plan.** The assignments below applied to the
> startup milestones. Use [AGENTS.md](../../../../AGENTS.md) for current
> review and merge instructions.

Follow [SKILL.md](../../../../SKILL.md) and the [platform roadmap](PLAN.md). [PR #13](https://github.com/coma8765/gta5-port-macos/pull/13) established the synthetic read and return in fixture C. After the user approves the next batch, open three independent pull requests from the same reviewed revision.

## Prepare the shared contracts

The lead delegates through the `codex` MCP tool. Give each task the revision, skill instructions, exact writable files, test commands, constraints and acceptance criteria. Use a separate worktree per task, read-only pseudo mounts for inputs and separate build, scratch, cache and save directories.

The integration owner coordinates shared headers, top-level CMake files, fixture generation and shared integration tests. Assign each shared file to one writer before work starts. Agree on how 5A describes mappings, bindings, TLS and initializers and how 5B applies them. Test each side with generated inputs and independent expectations.

## Parallel tasks

| Owner | Write scope | Independent review evidence |
| --- | --- | --- |
| 5A · Startup dependencies and imports | `src/loader/`, `src/runtime/preflight.*`, `tests/loader/`, `tests/integration/preflight.py` | Generated cases cover resolved, missing and ambiguous providers. Read-only reports explain each startup write and deferred call |
| 5B · CPU qualification | `src/cpu/`, `src/runtime/session.*`, `tests/cpu/`, `experiments/cpu/` | Generated startup ABI tests check entry registers, stack, TLS and initialization. Verify isolation, mediated calls, faults and cancellation for the selected mode |
| 6A · Visible Metal window | `src/macos/`, `experiments/gpu/`, `tests/gpu/` | A small opt-in demo presents synthetic output and closes cleanly. Default tests stay offscreen |

## Integrate and verify

1. Review each diff, new files and test output against the approved scope. Record the exact commits tested together.
2. Follow the [Release build](../../../../README.md#build-and-test) with CPU support enabled, then repeat in a separate directory with `-DPS5_CPU=OFF`. Run `ctest --test-dir build --output-on-failure` with each build path. Report missing tests, skips, failures and passes separately. Preserve raw and loaded A → B → A, C from both sources, cancellation, restart and A after a rejected call.
3. Run `python3 tests/cpu/serialized.py build` on the CPU build with no concurrent builds or tests. Check the report schema, 100 seeds, 20 cold launches, 100 cancellations within 100 ms each, switch counts and p95 times for both modes. Assess parallel execution separately.
4. Only the integration owner runs the [optional private checks](../../../../README.md#static-inspection-and-synthetic-execution) with `ctest --test-dir build -L private -V`. Verify an unchanged source hash, `executed` set to `false`, dependency and relocation counts and the evidence for each unresolved binding. Keep private inputs, reports and captures out of Git, CI artifacts and releases.

## Sequence the follow-ups

- **5C** can integrate 5A and 5B using generated tests. A private start requires both to pass together, including the roadmap’s live eligibility checks. Keep `inspect` and `check` read-only. A separate opt-in run stops at the first verified service boundary, earlier blocker or budget limit.
- **5D** reproduces the first verified service boundary in a generated fixture. Verify one service at a time before resuming the bounded run.
- **6B** starts after 6A using generated graphics independently of private startup. Live presentation requires both 6B and a 5D run that reaches a graphics submission.
