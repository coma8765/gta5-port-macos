"""Synthetic guest names and completed operations only."""

import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from import_lookups import correlate

ROOT = "eboot.bin"
GUEST = "Media/Plugins/guest.prx"
OTHER = "Media/Plugins/other.prx"
MISSING = "Media/Plugins/missing.prx"
REQUIRED = "Media/Plugins/required.prx"


def candidate(library, function="guestValue", importer=ROOT):
    return dict(importer=importer, library=library, function=function, sites=2,
                resolution="other_library", candidates=OTHER)


def event(seq, module, symbol="", outcome="ok", thread=1, importer=ROOT):
    handle = 1 if module == GUEST else 2
    ok = outcome == "ok"
    return dict(seq=seq, event=seq * 4, thread=thread, importer=importer, offset=64,
                op="resolve" if symbol else "load", module=module, symbol=symbol,
                handle=handle if symbol or ok else 0, provider=module if ok else "",
                outcome=outcome, result=(0 if symbol else handle) if ok else 0x80020003)


def policy(module, symbol="", fallback=(), required=True):
    return dict(importer=ROOT, module=module, symbol=symbol, fallback=fallback, required=required)


class LookupTests(unittest.TestCase):
    def check_log(self, records, rules=None, candidates=()):
        with tempfile.TemporaryDirectory() as folder:
            trace = Path(folder) / "worker.log"
            lines = ["ARM_STATIC_OWNER admitted=1\n"]
            for record in records:
                lines.append("PLUGIN_LOOKUP " + json.dumps(record) + "\n")
            trace.write_text("".join(lines))
            config = None
            if rules is not None:
                config = Path(folder) / "policy.json"
                config.write_text(json.dumps(rules))
            return correlate(candidates, trace, config)

    def test_guest_paths_and_known_requirements(self):
        rows = [candidate("/app0/" + MISSING), candidate("guest"), candidate(GUEST, "optionalHook"),
                candidate(OTHER), candidate("kernel32.dll", "GetTickCount"), candidate(REQUIRED)]
        rules = [policy(MISSING, fallback=[GUEST]), policy(GUEST, "optionalHook", required=False),
                 policy("kernel32.dll", "GetTickCount"), policy(REQUIRED)]
        records = [event(1, MISSING, outcome="missing"), event(2, GUEST),
                   event(3, GUEST, "optionalHook", "absent"), event(4, GUEST, "guestValue"),
                   event(5, OTHER), event(6, OTHER, "guestValue")]
        report = self.check_log(records, rules, rows)
        self.assertFalse(report["required_failures"])
        self.assertEqual([r["observation"] for r in report["candidates"]],
                         ["load_fallback", "resolved", "failed", "resolved", "unobserved", "unobserved"])
        self.assertEqual(report["events"][1]["fallback_for"], 1)
        self.assertEqual(report["events"][2]["requirement"], "optional")
        self.assertEqual(report["candidates"][1]["resolves"], [4])
        self.assertEqual(report["candidates"][3]["resolves"], [6])
        self.assertEqual(report["candidates"][1]["resolution"], "other_library")
        records.append(event(7, REQUIRED, outcome="missing"))
        self.assertEqual(self.check_log(records, rules)["required_failures"], [7])
        self.assertFalse(self.check_log(records)["required_failures"])

    def test_do_not_infer_resolution_from_a_load_or_name(self):
        records = [event(1, GUEST), event(2, "another/guest.prx", "guestValue"),
                   event(3, GUEST, "guestValue", importer=OTHER)]
        rows = [candidate(GUEST), candidate("guest.prx"), candidate("guest.dll"),
                candidate(GUEST, importer=OTHER)]
        report = self.check_log(records, [policy(GUEST, "guestValue")], rows)
        self.assertFalse(report["required_failures"])
        self.assertEqual([r["observation"] for r in report["candidates"]],
                         ["loaded", "ambiguous", "unobserved", "resolved"])

    def test_fallback_requires_an_explicit_ordered_match(self):
        first = event(1, GUEST, "call", "absent")
        second = event(2, OTHER, "call")
        rule = policy(GUEST, "call", [OTHER])
        for changes in (dict(thread=2), dict(importer=OTHER), dict(event=2),
                        dict(symbol="otherCall"), dict(outcome="absent", provider="", result=0x80020003)):
            result = self.check_log([first, dict(second, **changes)], [rule])
            self.assertEqual(result["required_failures"], [1])
        self.assertEqual(self.check_log([first, second], [policy(GUEST, "call")])["required_failures"], [1])
        records = [first, event(2, MISSING, "call", "absent"), event(3, OTHER, "call")]
        self.assertEqual(self.check_log(records, [rule])["required_failures"], [1])
        rule["fallback"] = [MISSING, OTHER]
        result = self.check_log(records, [rule], [candidate(GUEST, "call")])
        self.assertFalse(result["required_failures"])
        self.assertEqual(result["events"][0]["recovered_by"], 3)
        self.assertEqual(result["candidates"][0]["observation"], "fallback")

    def test_incomplete_and_malformed_input(self):
        first = event(1, MISSING, outcome="missing")
        end = {"truncated": True}
        rule = policy(MISSING, fallback=[GUEST])
        result = self.check_log([first, end], [rule])
        self.assertTrue(result["truncated"])
        self.assertFalse(result["required_failures"])
        for records in ([first, first], [event(2, GUEST)], [end, first],
                        [dict(first, provider=OTHER)], [dict(first, handle=True)], [dict(first, offset=-1)],
                        [dict(first, result=0)], [dict(first, module="x" * 32768)]):
            with self.assertRaises(ValueError):
                self.check_log(records)
        for rules in ([rule, rule], [policy(GUEST, fallback=[GUEST])], [policy(GUEST, required=1)]):
            with self.assertRaises(ValueError):
                self.check_log([first], rules)

    def test_bounded_observation_window(self):
        records = [event(i, GUEST) for i in range(1, 4097)]
        self.assertEqual(len(self.check_log(records)["events"]), 4096)
        with self.assertRaises(ValueError):
            self.check_log([*records, event(4097, GUEST)])


if __name__ == "__main__":
    unittest.main()
