# Isolated implementation and review

Follow [SKILL.md](../../../SKILL.md) and the [platform roadmap](PLAN.md). [PR #8](https://github.com/coma8765/gta5-port-macos/pull/8) established the [Step 2 baseline](STEP2.md). The next batch targets a checked service return in a synthetic guest and better read-only startup diagnostics. Begin implementation once the user approves the plan.

For a loader-only run, follow the [Step 3 runbook](STEP3-RUNBOOK.md). It subdivides loader and reporting work among three agents. Run those assignments in place of the loader and preflight assignments below to avoid overlapping edits.

## Prepare the shared contracts

The lead delegates through the `codex` MCP tool. Give each task the approved revision, active skill instructions, exact writable files, test commands, constraints and acceptance criteria. Start from one reviewed base in separate worktrees. Use task-local pseudo mounts for read-only inputs and separate build, scratch, cache and save directories.

The integration owner coordinates one small contract change before parallel implementation. Agree on the provider and binding records, guest-memory copy results, typed service exit and fixture C calling convention. Keep the guest program, expected bytes and error codes independent of the handler implementation. Use test doubles at these boundaries until the branches are integrated.

## Parallel tasks

| Owner | Write scope | Independent review evidence |
| --- | --- | --- |
| Loader | `src/loader/`, `tests/loader/` | Provider collision, function versus data, incompatible ABI, unknown version and weak-addend cases. Explain every unresolved binding |
| CPU and memory | `src/cpu/`, `tests/cpu/`, `experiments/cpu/` | Cross-page checks, zero partial writes, exact fault reasons, direct syscall rejection and two-context cancellation |
| Runtime services | `src/services/`, `src/runtime/session.*`, `tests/services/` | Session-local read handler and dispatch. Check success, short reads, EOF, invalid handles, rejected traps and reset with test doubles |
| Offline graphics | `src/gpu/`, `experiments/gpu/`, `tests/gpu/` | Vary a decoded guest literal, verify predicted pixels and reject unsupported encodings at the correct offset |

The integration owner controls public headers, build wiring, `src/runtime/preflight.*`, `tools/fixtures/`, `tests/fixtures/` and `tests/integration/`. Assign the exFAT up-case table regression as a separate content follow-up. It does not block the service experiment.

## Integrate and verify

1. Review each diff, new files and test output. Submit changes through pull requests. Record the exact component commits in the combined review and keep one integration target.
2. Rebuild cleanly with and without CPU support. Run CTest and report passes, skips and failures separately. Preserve raw and loaded A → B → A. Run C from directory and image sources, then repeat A after a rejected C call. Verify that expired handles and callbacks cannot cross sessions.
3. Run `python3 tests/cpu/serialized.py build` separately from CTest with no concurrent builds. Check the report schema, 100 scheduling seeds, 20 cold launches, 100 cancellations, switch counts and p95 times for both benchmark modes. Report the parallel configuration separately.
4. Only the integration owner runs the optional private inventory checks. Verify the source hash before and after, `executed: false`, all dependency and relocation counts, and explicit unresolved evidence for each startup write. Keep private inputs, captures and reports out of Git and releases.
5. Review the synthetic service results, private blockers and offline graphics separately. Keep the CLI read-only. A later live startup experiment depends on the eligibility checks in Step 4 of the roadmap.
