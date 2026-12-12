# Isolated implementation and review

Follow the repository [SKILL.md](../../../SKILL.md) for the [PS5 platform plan](PLAN.md). Step 1 was reviewed in [PR #2](https://github.com/coma8765/gta5-port-macos/pull/2). Start the next implementation batch after the user approves it.

## Next batch

The lead delegates implementation through the `codex` MCP tool. Assign separate worktrees from the same reviewed base. Give each worker the approved plan revision, current skill instructions, exact writable files, frozen contracts, test commands, constraints and pass criteria. Check that each worktree has the intended instructions before starting work.

The integration owner first agrees on the read-only tree, module plan, CPU exit and graphics submission interfaces with the workers. Use small in-memory inputs for each component so the four tasks can proceed independently.

| Task | Write scope | First result |
| --- | --- | --- |
| Content | `src/content/`, `tests/content/` | Nested directory and image parity, malformed input checks |
| Loader | `src/loader/`, `tests/loader/` | Per-module mappings, symbol bindings, TLS, initialization order and relocation blockers |
| CPU | `src/cpu/`, `experiments/cpu/`, `tests/cpu/` | Shared-memory context switch tests and separate serialized and concurrent results |
| Offline graphics | `src/gpu/`, `experiments/gpu/`, `tests/gpu/` | Independent decoder regression and offscreen pixel comparison |
| Integration | Shared headers, CMake files, `src/runtime/`, `tools/fixtures/`, `tests/fixtures/`, `tests/integration/` | Scheduler policy, raw and loaded A/B comparisons, session resets and read-only startup report |

The scopes above reserve ownership. Enumerate the actual files before each delegation. The integration owner maintains build wiring and shared headers, combines the four results and records blocked tests. Keep the private inventory path disconnected from execution in this batch.

Use task-local pseudo mounts for read-only inputs and separate writable build, scratch, cache and save directories. The integration owner runs the private inventory regression using a read-only mount or handle for the image. Keep the image out of worktrees. Keep public third-party captures in an optional local cache with revision, license and SHA-256 recorded. Default tests must work offline without any private files.

## Integration and later work

1. Inspect `git diff`, staged changes and untracked files after each handoff. Check logic, API ownership, plan compliance and the absence of sensitive or third-party data in commits.
2. Configure a clean build, run each library's tests and the combined CTest suite, then run the relevant opt-in local checks. Verify the input hash before and after. Record the first failure and its reproducer.
3. Run the full CPU comparison separately from CTest. Record the backend, scheduling mode, seeds, correctness, cancellation and timing results. Retain the parallel failure even if serialized tests pass.
4. Review the startup report, CPU decision and offline graphics evidence together. Schedule the first live service call only after the qualification criteria in Step 4 of the plan are met. Confirm that the CPU and loader can stop at a known service boundary on synthetic inputs first.
