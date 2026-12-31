# Working on the macOS compatibility platform

## Start with the task

Act as the technical lead. Read the relevant code and tests, then get the
maintainer's approval for a step-by-step plan before implementation.
Explain the problem, who it affects and why the change matters. Identify
the files in scope and connect each step to an acceptance criterion.

Give every plan a measurable goal and a repeatable check. For performance
work, record the baseline, target, unit and workload. For a bug, describe
a reproducible failure and the expected result. Repeat the same check
after the change and report the actual result against the target.

- Use the [project status](docs/STATUS.md) to find the relevant issue and
  prior results. Check the latest discussion before repeating an experiment.
- Use the [documentation index](docs/README.md) to find the relevant
  [architecture notes](docs/architecture/README.md). Verify the commands
  against the current code and update the guide if the behavior changes.
- Use the [testing guide](docs/testing/README.md) to choose checks, the
  [benchmarking guide](docs/benchmarking/README.md) for performance claims
  and the [UI guide](docs/user_interface/README.md) for launcher behavior.
- Follow the [security and reporting guidance](docs/SECURITY.md).
  Keep game images, keys, proprietary binaries, raw captures and private
  logs out of Git and public reports.

## Keep one game path

- Use [Automatic](docs/architecture/README.md) for every title. Derive the
  launch plan from the selected source. Fix missing capabilities in the
  shared loader, runtime, services or renderer. Keep title-specific addresses,
  replay expectations and scripted inputs in tests.
- Use static ARM64 recompilation for new selections or a separate build
  with a matching pretrained program. Standalone FEXCore and Unicorn
  execution is deprecated. Preserve the current checked fallback and
  reference tests while those dependencies remain in the implementation.
- For changes that affect game selection, test A → B → A in fresh sessions
  and check cache reuse separately. Report the first unverified stage.
  Distinguish compilation, execution, presentation and interactive play.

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
- Validate locally. Run [independent checks in parallel](docs/testing/README.md#local-parallel-checks).
  Run timed benchmarks, serialized CPU experiments and visible desktop
  checks one at a time on an idle host.
- For code changes, follow the [build and test instructions](README.md#build-and-test).
  Check which tests CMake registered. Report passes, failures, skips and
  missing tests separately. Distinguish generated tests from live observations.
- For documentation changes, check links and verify claims against the code,
  test results or linked reports.
- Record decisions and experiment results when they explain a constraint
  or rule out an approach. Include the revision, conditions and evidence.
- Submit changes through a pull request. Post review findings and local
  validation results on the PR.

## Merge approval

You may approve the work and merge without asking the maintainer again
only when the PR links to an issue, implements exactly its stated scope
and provides evidence for every acceptance criterion. Match each criterion
to its check and observed result in the PR. A missing, skipped or
inconclusive check leaves that criterion unverified.

Otherwise, get explicit approval from the maintainer before merging.
Always follow the repository's required checks and review rules.
