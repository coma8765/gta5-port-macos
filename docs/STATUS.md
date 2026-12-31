# Project status

The goal is interactive play through the same **Automatic** launcher and
runtime for every title. A new selection can produce a different signed
worker. Adding a game should only require selecting a different source.
Fix missing capabilities in the shared implementation.

## What works in the code

At [`5480f52`](https://github.com/coma8765/gta5-port-macos/commit/5480f529554a49bb7cf7254f38786ee73171c4166cbcbfbcdd912658613afeda),
the [shared session](architecture/README.md) accepts a package or extracted
folder. The [recommended build](../README.md#build-and-test) opts into
static ARM64 recompilation. A separate build can link a registry of
pretrained programs. The ordinary first-touch configuration still exists.
FEXCore and Unicorn remain checked fallback dependencies.

The [generated worker test](../tests/runtime/static_worker.py) switches
A → B → A and rejects a mismatched worker. To [qualify two games](testing/RUNTIME.md#proposed-two-game-qualification),
repeat the sequence in fresh sessions, record cold and warm cache states
and verify presentation and input independently for each title. The
reports below do not establish that full result.

## Reported results

- **Animal Well** — On `16b124c`, a tester started with empty shader and
  worker caches, reached the menu, entered gameplay, moved and jumped.
  The [cold launch report](https://github.com/coma8765/gta5-port-macos/issues/1497#issuecomment-8216090511)
  records the build and settings.
- **The Pathless** — The [warm restart report](https://github.com/coma8765/gta5-port-macos/issues/1574)
  records successful Metal presentation followed by `invalid_scoped_image_input`
  at the loading screen. That run did not establish the cause or verify gameplay.
- **Vampire Survivors** — [The validation task](https://github.com/coma8765/gta5-port-macos/issues/1510)
  calls for a cold launch through the shared renderer. Treat gameplay as
  unverified until a run records that outcome.
- **Static call fusion** — None of the 560 candidate sites in the tested
  Animal Well image passed the eligibility checks. The [experiment](architecture/STATIC_CALL_FUSION.md)
  ended before paired timing, and the code generator stayed unchanged.

## Tracking issues

Check the [issue tracker](https://github.com/coma8765/gta5-port-macos/issues)
for current priorities. The linked reports apply to their original revisions.

- [Static execution](https://github.com/coma8765/gta5-port-macos/issues/1588)
  tracks runtime performance, including [memory checks](https://github.com/coma8765/gta5-port-macos/issues/1604),
  [service calls](https://github.com/coma8765/gta5-port-macos/issues/1605)
  and [sorting](https://github.com/coma8765/gta5-port-macos/issues/1606).
  Follow [compiled callbacks](https://github.com/coma8765/gta5-port-macos/issues/1611)
  and [static metadata](https://github.com/coma8765/gta5-port-macos/issues/1622)
  for the corresponding compiler work.
- [Cold build targets](https://github.com/coma8765/gta5-port-macos/issues/1546)
  cover worker preparation time. Use the [measurement procedure](architecture/COLD_BUILD_AUDIT.md)
  to compare builds and the [reference checks](architecture/STATIC_REFERENCE.md)
  to compare behavior.
- The [Animal Well issue](https://github.com/coma8765/gta5-port-macos/issues/1490)
  tracks Metal rendering across cold launches and warm restarts. Separate
  issues cover shader failures in [The Pathless](https://github.com/coma8765/gta5-port-macos/issues/1509)
  and [Vampire Survivors](https://github.com/coma8765/gta5-port-macos/issues/1510).
