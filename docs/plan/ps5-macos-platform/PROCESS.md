# Isolated implementation and review

Follow the repository [SKILL.md](../../../SKILL.md) for the [PS5 platform plan](PLAN.md). The current deliverable is a plan. Implementation starts after the user approves it.

## First batch

The lead delegates implementation through the `codex` MCP tool. Assign separate worktrees from the same reviewed base. Give each worker the approved plan revision, current skill instructions, exact writable files, frozen contracts, test commands, constraints and pass criteria. Check that each worktree has the intended instructions before starting work.

| Task | Write scope | First result |
| --- | --- | --- |
| Build and fixtures | Root CMake files, `.gitignore`, `tools/fixtures/`, `tests/fixtures/`, `tests/CMakeLists.txt` | Reproducible A/B guest bytes, tool versions and expected states |
| CPU comparison | `experiments/cpu/`, `tests/cpu/` | Correctness results, control and isolation failures, p95 timings per candidate |
| Graphics feasibility | `experiments/gpu/`, `tests/gpu/` | Independent packet and state checks, missing-data diagnostics and shader evidence |
| Content and startup | `src/content/`, `src/loader/`, `tests/content/`, `tests/loader/` | Fixture mapping, dependency graph and earliest verified startup boundary |

The scopes above reserve ownership. Enumerate the actual files before each delegation. Keep build wiring and changes to shared public headers under one integration owner. Start CPU and graphics experiments with independent inputs. Connect the selected CPU candidate to the startup attempt only after the checks in step 1B. Record blocked tests explicitly.

Use task-local pseudo mounts for read-only inputs and separate writable build, scratch, cache and save directories. The integration owner runs the private startup check in step 1D using the workers' outputs and a read-only mount or handle for the image. Keep the image out of worktrees. Keep public third-party captures in an optional local cache with revision, license and SHA-256 recorded. Default tests must work offline without any private files.

## Integration and later work

1. Inspect `git diff`, staged changes and untracked files after each handoff. Check logic, API ownership, plan compliance and the absence of sensitive or third-party data in commits.
2. Configure a clean build, run each library's tests and the combined CTest suite, then run the relevant opt-in local checks. Verify the input hash before and after. Record the first failure and its reproducer.
3. Review the CPU decision, graphics evidence and startup blockers together. Continue content, loader and runtime work against fixed library contracts. Run offline graphics and host-adapter tasks independently until live guest submissions are available.
4. Integrate a guest call, a draw and a flip before expanding coverage. Confirm the app and CLI share one launch path and repeat the multi-session checks in the plan.
