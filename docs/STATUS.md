# Project status

This snapshot describes [`master` at `1d396b6`](https://github.com/coma8765/gta5-port-macos/commit/1d396b66074105971d3bc5d9b503d1c734cb26c85ff464ebaa1d8c782b4c84fa).
Each result below applies to the build and conditions in its linked report.
Check the [open issues](https://github.com/coma8765/gta5-port-macos/issues)
for current priorities.

## Execution on Apple silicon

The [standard Release build](../README.md#build-and-test) compiles guest code
on first use. The optional [static build](architecture/STATIC_COMPILATION_ARCHITECTURE.md)
prepares a signed ARM64 worker before launch. Both paths require the runtime
to admit an ARM64 session before it can execute guest code.

## Reported results

- **Animal Well** — On `16b124c`, a tester started with empty shader and
  worker caches, reached the menu, entered gameplay, moved and jumped.
  The [cold launch report](https://github.com/coma8765/gta5-port-macos/issues/1497#issuecomment-8216090511)
  records the build and settings.
- **The Pathless** — The [warm restart report](https://github.com/coma8765/gta5-port-macos/issues/1574)
  records successful Metal presentation followed by `invalid_scoped_image_input`
  at the loading screen. That run did not establish the cause or verify gameplay.
- **Static call fusion** — None of the 560 candidate sites in the tested
  Animal Well image passed the eligibility checks. The [experiment](architecture/STATIC_CALL_FUSION.md)
  ended before paired timing, and the code generator stayed unchanged.

## Open work

- [Static execution](https://github.com/coma8765/gta5-port-macos/issues/1588)
  tracks runtime performance, including [memory checks](https://github.com/coma8765/gta5-port-macos/issues/1604),
  [service calls](https://github.com/coma8765/gta5-port-macos/issues/1605)
  and [sorting](https://github.com/coma8765/gta5-port-macos/issues/1606).
- [Cold build targets](https://github.com/coma8765/gta5-port-macos/issues/1546)
  cover worker preparation time. Use the [measurement procedure](architecture/COLD_BUILD_AUDIT.md)
  to compare builds and the [reference checks](architecture/STATIC_REFERENCE.md)
  to compare behavior.
- The [Animal Well issue](https://github.com/coma8765/gta5-port-macos/issues/1490)
  tracks Metal rendering across cold launches and warm restarts. Separate
  issues cover shader failures in [The Pathless](https://github.com/coma8765/gta5-port-macos/issues/1509)
  and [Vampire Survivors](https://github.com/coma8765/gta5-port-macos/issues/1510).
