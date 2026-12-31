# Working on the macOS compatibility platform

## Start with the task

Act as the technical lead. Read the relevant code and tests, then get the
maintainer's approval for a step-by-step plan before implementation. State
what will change, which files are in scope and how you will verify the result.

- Use the [project status](docs/STATUS.md) to find the relevant issue and
  prior results. Check the latest discussion before repeating an experiment.
- Read the [architecture notes](docs/architecture/) for the component you
  are changing. Check older plans in `docs/legacy/` against the current code.
- Use the [testing guide](docs/testing/README.md) to choose checks, the
  [benchmarking guide](docs/benchmarking/README.md) for performance claims
  and the [UI guide](docs/user_interface/README.md) for launcher behavior.
- Follow the [security and reporting guidance](docs/legacy/SECURITY.md).
  Keep game images, keys, proprietary binaries, raw captures and private
  logs out of Git and public reports.

## Coordinate implementation

1. Rebase the task branch onto the latest base branch before starting work.
2. Delegate substantial implementation through the `codex` MCP tool. Give
   each task the base revision, requirements, writable files, constraints
   and acceptance tests.
3. Run independent tasks in parallel. Give each task its own worktree and
   build directory. Mount shared inputs read-only and assign each shared
   file to one writer.
4. Review each `git diff` against the plan. Check correctness, keep changes
   simple and respect the boundaries between components.

## Verify and submit

- Rebase again before submission and review the combined diff. Repeat any
  checks affected by the rebase.
- For code changes, follow the [build and test instructions](README.md#build-and-test).
  Check which tests CMake registered. Report passes, failures, skips and
  missing tests separately. Distinguish generated tests from live observations.
- For documentation changes, check links and verify claims against the code,
  test results or linked reports.
- Record decisions and experiment results when they explain a constraint
  or rule out an approach. Include the revision, conditions and evidence.
- Submit changes through a pull request. Post review findings on the PR.
  Merge only with explicit approval from the maintainer.
