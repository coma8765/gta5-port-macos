# Testing

Run commands from the repository root. The default suite uses generated
inputs. After setup, it needs no network access or game files.

## Quick checks without a build

Use Python 3.10 or newer for these checks. The static benchmark tests use
`zip(strict=True)` to detect mismatched records.

```sh
python3 -B tools/test_first_submission.py
python3 -B tools/test_cpu_bench.py
python3 -B .github/test_static_benchmark.py
python3 -B tests/macos/interactive_reports.py
```

These scripts check how the tools interpret generated timing and display
reports. To collect a measurement, follow the [benchmarking guide](../benchmarking/README.md).

## Choose a CTest run

Follow the [Release build instructions](../../README.md#build-and-test)
with `BUILD_TESTING=ON`. List the registered tests before choosing a filter.

```sh
ctest --test-dir build -N
```

| Change | Filter for `ctest -R` | What it checks |
| --- | --- | --- |
| Fixtures and loading | `^(fixture_digests\|content\|loader)$` | Fixture consistency, content access and module loading |
| Launcher | `^macos[.](selection\|display_drain\|interactive[.]reports)$` | Source selection, pending display work during Stop and generated reports |

For example, this command fails if the launcher filter matches no tests.

```sh
ctest --test-dir build --no-tests=error --output-on-failure \
  -R '^macos[.](selection|display_drain|interactive[.]reports)$'
```

Omit `-R` and its argument to run the full registered suite.

## Local parallel checks

After the build finishes, use one CTest process to schedule independent
checks. For example, these five tests can share up to four workers.

```sh
ctest --test-dir build --parallel 4 --no-tests=error --output-on-failure \
  -R '^(fixture_digests|content|loader|macos[.](selection|interactive[.]reports))$'
```

Check that all five names appear in the results. `--no-tests=error` catches
an empty selection but cannot detect one missing test. A single CTest
process respects `RUN_SERIAL` across its selection. Separate CTest processes
cannot coordinate those tests with one another.

Run the offscreen display check on a Mac with Metal access.

```sh
ctest --test-dir build --parallel 1 --no-tests=error --output-on-failure \
  -R '^macos[.]display_drain$'
```

Run [desktop checks](../../README.md#generated-interactive-desktop-checks),
the serialized CPU experiment and [timed benchmarks](../benchmarking/README.md)
one at a time, without other builds or tests on the host. Report the commit,
build options, worker count, selected tests and any missing coverage.

## Interpret the result

- **Missing** — Check the configuration and the names from `ctest -N`.
  Disabling `PS5_CPU` omits CPU coverage. An absent Unicorn Python package
  can leave out `synthetic_startup`.
- **Skipped** — Record the reason. For example, `macos.display_drain`
  returns 77 when it cannot find a Metal device. Check the skipped list
  even when CTest prints `100% tests passed`.
- **Failed** — Report the revision, build options, exact filter and first
  failing assertion. Follow the [reporting guidance](../legacy/SECURITY.md)
  when sharing results.
