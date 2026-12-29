"""Offline generated archives only. No guest, runner, or performance samples."""
import json
import os
from unittest.mock import patch
from pathlib import Path
import tempfile
import unittest

from tools import session_report as report
from tools.test_session_bench import HISTORICAL, LOG, NATIVE, REPORT


LIVE = (LOG.replace(NATIVE, "ARM_NATIVE 0 120 20 98 65 8 0 1 9000\n") +
        "ARM_OWNER 0 4 2 1\nFEX_FRAME 0 100 99 1" + " 0"*25 + "\n")


def save(path, value):
    path.write_text(json.dumps(value))


def fixture(folder, rev, binary, slots="ab", mode="legacy"):
    folder.mkdir()
    settings = dict(CMAKE_BUILD_TYPE="Release", PS5_CPU="ON", PS5_FEXCORE="ON",
                    PS5_FEX_CHECKED_IR="ON", PS5_ARM_NATIVE_HEADERS="one;two")
    indexed = {key: dict(path="/tools/" + key, sha256="e"*64) for key in report.startup.INDEXED}
    ctx = dict(indexed=indexed, boot="a"*64, cpu="cpu", compiler="compiler", os="os", settings=settings,
               inputs=["1"*64, "2"*64][:len(slots)], headers=["3"*64, "4"*64], fex="5"*64, unicorn="6"*64,
               args=report.startup.OPTIONS)
    ctx["generated"] = dict(mode=mode, graph="8"*64, recipe="a"*64, generator="b"*64, emitter="d"*64, registry="c"*64, programs=["1"*64, "2"*64])
    series = dict(revision=rev, binary=binary, context=ctx, warmup=[], summary={})
    pin = rev if rev in report.startup.BASE_MODES else None
    candidate = slots == "a" and pin is None
    log = HISTORICAL if pin else LIVE if candidate else LOG
    for slot in slots:
        series[slot] = []
        for n in range(3):
            run = folder / f"{slot}-{n}"
            run.mkdir()
            save(run / "stdout", REPORT)
            (run / "stderr").write_text(log)
            evidence = report.startup.score(REPORT, log, 0, require_coverage=candidate, archived_baseline=pin)
            row = dict(evidence, elapsed_ms=10+n, peers=0, exit_code=0, reason="submission_ready")
            series[slot if n else "warmup"].append(row)
        series["summary"][slot] = report.startup.summary(series[slot])
    save(folder / "results.json", series)
    sample = dict(submitted=900, rendered=12, host_present_ns=[0, 40_000_000, 100_000_000],
                  error=None, gpu_ms=7)
    menu = dict(compatible=True, samples=[sample, sample.copy()], workload="7"*64,
                cache="warm", indexed=indexed, options=["--execute-session", "--validate-runtime", "--extended-mappings"])
    return dict(revision=rev, binary=binary, context=ctx, a=menu, **({"b": None} if slots == "ab" else {}))


class ReportTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.base, self.trial = [Path(folder.name) / key for key in ("base", "trial")]
        self.left = fixture(self.base, report.BASE, "b"*64)
        self.right = fixture(self.trial, "c"*64, "d"*64)

    def audit(self):
        return report.audit(self.base, self.trial)

    def test_explicit_tool_pins_and_sanitized_environment(self):
        runner = report.startup
        paths = []
        for key in runner.INDEXED:
            path = self.base / key
            path.write_text(key)
            path.chmod(0o700)
            paths.append(runner.indexed_executable(str(path)))
        with self.assertRaises(ValueError):
            runner.indexed_config(paths[:2] + [None])
        argv = ["build", report.BASE, "a", "b", "output",
                "--indexed-first-draw", paths[0], "--indexed-spirv-val", paths[1],
                "--indexed-translate-stage", paths[2]]
        with patch("sys.stderr"), self.assertRaises(SystemExit):
            runner.arguments(argv[:-2])
        _, parsed = runner.arguments(argv)
        self.assertEqual(parsed, paths)
        pins = runner.indexed_config(parsed)
        with patch.dict(os.environ, {"PS5_INDEXED_FIRST_DRAW": "wrong", "DYLD_TEST": "bad"}, clear=True):
            self.assertEqual(runner.launch_env({}), {})
            self.assertEqual(runner.launch_env(pins), dict(zip(runner.INDEXED, paths)))
        Path(paths[-1]).write_text("changed")
        with self.assertRaises(ValueError):
            runner.launch_env(pins)

    def test_regeneration_keeps_workload_and_recipe_fixed(self):
        runner = report.startup
        for folder, current in ((self.base, False), (self.trial, True)):
            (folder / "tools").mkdir()
            (folder / "tools/arm_native.py").write_text("fixture")
            (folder / "tools/native_graph_emit.py").write_text("fixture")
            (folder / "tools/native_fp.py").write_text("fp::select_ss<" + ("{lhs}" if current else "old"))
            recipe = folder / "recipe"
            recipe.write_text("same generation inputs and options")
            header = folder / "program.hpp"
            body = ("static constexpr uint8_t bytes_0[] = {1};\n"
                    "static constexpr Span spans[] = {\n  {1, bytes_0},\n};\n"
                    "static constexpr Entry entries[] = {\n  {1, b1},\n};\n"
                    "if (!fp::select_ss<93, 0>(m, 1, uint32_t(v))) return;\n")
            header.write_text(body)
            if current:
                with self.assertRaisesRegex(ValueError, "stale scalar"):
                    runner.native_program(header, True)
                header.write_text(body.replace("v)))", "v), 3))"))
            (folder / "native_registry.hpp").write_text(f'#include "{header}"\n')
            (folder / "ps5_live").touch()
            path = folder / "results.json"
            series = report.load(path)
            ctx = series["context"]
            ctx["settings"]["PS5_ARM_NATIVE_HEADERS"] = str(header)
            ctx["headers"] = [runner.bench.digest(header)]
            ctx["generated"] = runner.generated(folder, folder, [str(header)], recipe)
            save(path, series)
            (folder / "native_registry.hpp").write_text('#include "wrong"\n')
            with self.assertRaisesRegex(ValueError, "registry"):
                runner.generated(folder, folder, [str(header)], recipe)
        self.assertEqual(len(self.audit()), 2)
        for field, value in (("recipe", "7"*64), ("programs", ["9"*64])):
            changed = report.load(path)
            changed["context"]["generated"][field] = value
            save(path, changed)
            with self.assertRaises(ValueError):
                self.audit()
            save(path, series)

    def test_graph_generator_and_header_must_agree(self):
        runner = report.startup
        folder = self.base
        tools = folder / "tools"
        tools.mkdir()
        (tools / "native_fp.py").write_text("fp::select_ss<{lhs}")
        graph = tools / "native_graph_emit.py"
        header = folder / "program.hpp"
        (folder / "native_registry.hpp").write_text(f'#include "{header}"\n')
        binary = folder / "ps5_live"
        body = ("static constexpr uint8_t bytes_0[] = {1};\n"
                "static constexpr Span spans[] = {\n  {1, bytes_0},\n};\n"
                "static constexpr Entry entries[] = {\n  {1, b1},\n};\n")

        def inspect(prefix):
            header.write_text(prefix + body)
            binary.touch()
            return runner.generated(folder, folder, [str(header)], None)

        for version in (1, 2):
            marker = f"#define PS5_ARM_OWNER_GRAPHS {version}\n"
            (tools / "arm_native.py").write_text(marker)
            graph.write_text("control_{name}" if version == 1 else "ordinary(pc)")
            prefix = marker + "#define PS5_ARM_DATA_OFFSETS 1\n"
            with self.assertRaisesRegex(ValueError, "registry"):
                inspect(prefix)
            guard = "#if defined(PS5_ARM_OWNER_GRAPHS) && PS5_ARM_OWNER_GRAPHS != 2\n#endif\n"
            (folder / "native_registry.hpp").write_text(
                f'#include "{header}"\n' + (guard if version == 2 else "") +
                "#ifdef PS5_ARM_OWNER_GRAPHS\n Program::Data::owner\n#endif\n")
            result = inspect(prefix)
            self.assertEqual(result["mode"], f"owner-v{version}")
            self.assertEqual(result["graph"], runner.bench.digest(graph))
            for bad in ("", marker, marker + prefix, prefix.replace(str(version), "3")):
                with self.assertRaisesRegex(ValueError, "graph mode"):
                    inspect(bad)
        for bad in (prefix.replace("GRAPHS 2", "GRAPHS 1"), prefix + "control_graph1(m);\n"):
            with self.assertRaisesRegex(ValueError, "graph"):
                inspect(bad)
        inspect(prefix)
        future = binary.stat().st_mtime + 10
        os.utime(graph, (future, future))
        with self.assertRaisesRegex(ValueError, "regenerate"):
            runner.generated(folder, folder, [str(header)], None)

    def test_explicit_pins_and_incompatible_graphs(self):
        pin = report.startup.OWNER_BASE
        base = report.load(self.base / "results.json")
        trial = report.load(self.trial / "results.json")
        base["revision"] = pin
        for folder, data in ((self.base, base), (self.trial, trial)):
            data["context"]["generated"]["mode"] = "owner-v1"
            save(folder / "results.json", data)
        with self.assertRaisesRegex(ValueError, "build pair"):
            self.audit()
        self.assertEqual(report.audit(self.base, self.trial, pin)[0]["native_mode"], "owner-v1")
        native = trial["context"]["generated"]
        native["mode"] = "owner-v2"
        save(self.trial / "results.json", trial)
        with self.assertRaisesRegex(ValueError, "different native"):
            report.audit(self.base, self.trial, pin)
        native["mode"] = "owner-v1"
        native["graph"] = "9"*64
        with self.assertRaisesRegex(ValueError, "different conditions"):
            report.startup.compare(base, trial)
        del native["graph"]
        with self.assertRaisesRegex(ValueError, "identity"):
            report.startup.compare(base, trial)
        base["context"]["generated"]["mode"] = "owner-v2"
        with self.assertRaisesRegex(ValueError, "pinned revision"):
            report.startup.compare(base, trial)

    def test_frame_durations_are_not_presentations(self):
        for key in ("guest_ms", "runtime_ms", "gpu_ms"):
            data = json.loads(json.dumps(self.left))
            row = data["a"]["samples"][0]
            row[key] = row.pop("host_present_ns")
            save(self.base / "menu.json", data)
            with self.assertRaisesRegex(ValueError, "presentation"):
                self.audit()

    def test_identical_wrong_menu_mode_or_tools(self):
        options = self.left["a"]["options"]
        for key, value in (("options", ["--execute-scoped"]), ("indexed", {}),
                           ("options", [*options, "--unicorn"]), ("options", [*options, "--experimental-fexcore"])):
            for folder, original in ((self.base, self.left), (self.trial, self.right)):
                data = json.loads(json.dumps(original))
                data["a"][key] = value
                save(folder / "menu.json", data)
            with self.assertRaises(ValueError):
                self.audit()

    def test_first_packet_and_missing_menu_never_supply_fps(self):
        for item in self.audit():
            self.assertEqual(item["candidate"]["median_ms"], 11.5)
            self.assertIsNone(item["delta_presentation_fps"])
        self.left["a"] = dict(compatible=False, samples=[])
        save(self.base / "menu.json", self.left)
        save(self.trial / "menu.json", self.right)
        item = self.audit()[0]
        self.assertIsNone(item["delta_presentation_fps"])
        self.assertTrue(item["candidate_menu"]["compatible"])

    def test_only_host_intervals_supply_rate(self):
        for row in self.right["a"]["samples"]:
            row.update(host_present_ns=[5, 25_000_005], gpu_ms=None)
        save(self.base / "menu.json", self.left)
        save(self.trial / "menu.json", self.right)
        item = self.audit()[0]
        self.assertEqual(item["baseline_menu"]["presentation_fps"]["median"], 20)
        self.assertEqual(item["baseline_menu"]["gpu_ms"]["median"], 7)
        self.assertIsNone(item["candidate_menu"]["gpu_ms"])
        self.assertEqual(item["candidate_menu"]["counts"][0],
                         dict(submitted=900, rendered=12, presented=2))
        self.assertEqual(item["delta_presentation_fps"], 20)

    def test_reject_unmatched_archives(self):
        path = self.base / "results.json"
        original = path.read_text()
        for keys, value in [(("revision",), "e"*64), (("binary",), "d"*64),
                            (("context","cpu"), "other"), (("context","inputs"), ["2"*64,"1"*64]),
                            (("context","settings","CMAKE_BUILD_TYPE"), "Debug"),
                            (("context","settings","PS5_FEX_CHECKED_IR"), "OFF"),
                            (("context","indexed",report.startup.INDEXED[0],"sha256"), "9"*64),
                            (("context","args"), []), (("a",1,"entries"), 21),
                            (("b",0,"presented_frames"), 1), (("a",0,"exit_code"), False)]:
            data = json.loads(original)
            parent = data
            for key in keys[:-1]:
                parent = parent[key]
            parent[keys[-1]] = value
            save(path, data)
            with self.subTest(keys=keys), self.assertRaises(ValueError):
                self.audit()

    def test_matching_but_inadequate_evidence(self):
        for folder in (self.base, self.trial):
            path = folder / "results.json"
            series = report.load(path)
            series["context"]["inputs"] = ["1"*64]*2
            save(path, series)
        with self.assertRaisesRegex(ValueError, "workload"):
            self.audit()

    def test_require_archived_warm_cache(self):
        for bad in (LOG.replace("hit", "miss"), LOG + '"qualification_cache": "miss"'):
            (self.trial / "b-2" / "stderr").write_text(bad)
            with self.assertRaises(ValueError):
                self.audit()

    def test_candidates_cannot_reuse_historical_backend(self):
        with self.assertRaises(ValueError):
            report.archive(self.base)
        (self.trial / "b-2" / "stderr").write_text(HISTORICAL)
        with self.assertRaises(ValueError):
            self.audit()

    def test_reject_menu_mismatch_and_counter_proxies(self):
        save(self.base / "menu.json", self.left)
        for key, value in [("cache", "cold"), ("options", []), ("workload", "8"*64),
                           ("host_present_ns", []), ("host_present_ns", [1,1]),
                           ("host_present_ns", [4,3]), ("rendered", 2), ("submitted", True),
                           ("presentation_fps", 900), ("error", "timeout"), ("gpu_ms", -1)]:
            data = json.loads(json.dumps(self.right))
            menu = data["a"]
            (menu if key in menu else menu["samples"][0])[key] = value
            save(self.trial / "menu.json", data)
            with self.subTest(key=key), self.assertRaises(ValueError):
                self.audit()

class SingleReportTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.base, self.trial = [Path(folder.name) / key for key in ("base", "trial")]
        self.left = fixture(self.base, report.BASE, "b"*64, "a")
        self.right = fixture(self.trial, "c"*64, "d"*64, "a")

    def test_collection_and_offline_cli(self):
        runner = report.startup
        output = self.trial.parent / "output"
        args = [str(self.trial), self.right["revision"], str(self.base), str(output)]
        (self.trial / "ps5_live").write_text("fixture")
        rows = report.load(self.trial / "results.json")

        def generated(binary, source, folder, lease, *, warmup, indexed, require_coverage):
            self.assertTrue(require_coverage)
            self.assertEqual(source, self.base.resolve())
            self.assertEqual(warmup, folder.name == "a-0")
            self.assertEqual(indexed, self.right["context"]["indexed"])
            folder.mkdir()
            save(folder / "stdout", REPORT)
            (folder / "stderr").write_text(LIVE)
            return rows["warmup"][0] if warmup else rows["a"][int(folder.name[-1])-1]

        with patch("sys.argv", ["session_bench", "--single", "--runs", "2", *args]), \
                patch.object(runner.bench, "host_lock"), patch.object(runner, "context", return_value=rows["context"]), \
                patch.object(runner, "measure", side_effect=generated) as collect, patch("builtins.print"):
            runner.main()
        self.assertEqual(collect.call_count, 3)
        with patch("builtins.print") as emit:
            report.main(["--single", str(output)])
        result = json.loads(emit.call_args.args[0])
        self.assertEqual(result["candidate"], dict(median_ms=11.5, min_ms=11, max_ms=12))
        self.assertEqual(len(result["samples"]), 2)
        for sample in result["samples"]:
            self.assertEqual([sample[key] for key in ("precompiled_charges", "checked_charges",
                              "other_charges", "total_charges", "precompiled_pct", "owner_runs",
                              "adapter_runs", "rejected")], [98, 1, 1, 100, 98.0, 4, 2, 0])
        self.assertIsNone(result["candidate_menu"])
        self.assertEqual(result["startup_unavailable"], "no baseline archive")
        for bad in (args, ["--single", *args, "extra"]):
            with patch("sys.stderr"), self.assertRaises(SystemExit):
                runner.arguments(bad)
        with self.assertRaises(ValueError):
            report.audit(self.base, output)
        with patch("sys.stderr"), self.assertRaises(SystemExit):
            report.main([str(output)])

    def test_single_candidate_coverage(self):
        score = report.startup.score
        # Qualification engines cannot provide or dilute the final counters.
        earlier = "CPU_BACKEND native-arm64\n" + NATIVE
        self.assertEqual(score(REPORT, earlier + LIVE, 0, require_coverage=True)["precompiled_pct"], 98)
        for bad in (LOG, LIVE.replace(" 98 ", " 97 "), LIVE.replace(" 4 2 1", " 0 2 0"),
                    LIVE.replace(" 8 0 1", " 8 1 1"), LIVE.replace(" 100 99", " 98 98"),
                    LIVE.replace("ARM_OWNER 0", "ARM_OWNER 1"), LIVE + "ARM_OWNER 0 4 2 1\n",
                    LIVE.replace(" 0 ", " 1 ", 1), LIVE + earlier):
            with self.subTest(log=bad), self.assertRaisesRegex(ValueError, "coverage"):
                score(REPORT, bad, 0, require_coverage=True)
        for index in (0, 1, 2):
            path = self.trial / f"a-{index}" / "stderr"
            path.write_text(LIVE.replace(" 4 2 1", " 0 2 0"))
            with self.assertRaisesRegex(ValueError, "coverage"):
                report.single_report(self.trial)
            path.write_text(LIVE)

    def test_offline_counter_tampering(self):
        path = self.trial / "results.json"
        for key in ("total_charges", "precompiled_charges", "other_charges", "checked_charges",
                    "precompiled_pct", "owner_runs", "adapter_runs", "rejected"):
            data = report.load(path)
            data["a"][0][key] += 1
            save(path, data)
            with self.subTest(key=key), self.assertRaisesRegex(ValueError, "evidence"):
                report.single_report(self.trial)
            data["a"][0][key] -= 1
            save(path, data)

    def test_absolute_cross_mode(self):
        self.right["context"]["generated"]["mode"] = "owner-v2"
        path = self.trial / "results.json"
        save(path, dict(report.load(path), context=self.right["context"]))
        save(self.trial / "menu.json", self.right)
        for baseline in (None, self.base):
            result = report.single_report(self.trial, baseline)
            self.assertIn("different native", result["startup_unavailable"])
            self.assertIsNone(result["delta_ms"])
            self.assertIsNone(result["delta_presentation_fps"])
            self.assertEqual(result["candidate_menu"]["presentation_fps"]["median"], 20)
            self.assertEqual(result["candidate_menu"]["counts"][0]["rendered"], 12)
        (self.trial / "a-2" / "stderr").write_text(LOG.replace("hit", "miss"))
        with self.assertRaisesRegex(ValueError, "cache miss"):
            report.single_report(self.trial)

    def test_matched_and_unmatched(self):
        save(self.trial / "menu.json", self.right)
        self.assertIsNone(report.single_report(self.trial, self.base)["delta_presentation_fps"])
        save(self.base / "menu.json", self.left)
        matched = report.single_report(self.trial, self.base)
        self.assertEqual((matched["delta_ms"], matched["delta_presentation_fps"]), (0, 0))
        self.left["a"]["cache"] = "cold"
        save(self.base / "menu.json", self.left)
        result = report.single_report(self.trial, self.base)
        self.assertEqual(result["delta_ms"], 0)
        self.assertEqual(result["menu_unavailable"], "different menu conditions")
        self.assertIsNone(result["delta_presentation_fps"])

    def test_single_rejects_invalid_evidence_and_keeps_absolute_on_host_change(self):
        path = self.base / "results.json"
        data = report.load(path)
        data["context"]["cpu"] = "other"
        save(path, data)
        result = report.single_report(self.trial, self.base)
        self.assertIsNone(result["delta_ms"])
        self.assertEqual(result["candidate"]["median_ms"], 11.5)
        data["b"] = []
        save(path, data)
        with self.assertRaisesRegex(ValueError, "completed series"):
            report.single_report(self.trial, self.base)
        save(self.trial / "menu.json", dict(self.right, b=None))
        with self.assertRaisesRegex(ValueError, "single menu"):
            report.single_report(self.trial)

    def test_gpu_without_presentation(self):
        for row in self.right["a"]["samples"]:
            row["host_present_ns"] = None
        save(self.trial / "menu.json", self.right)
        absolute = report.single_report(self.trial)["candidate_menu"]
        self.assertIsNone(absolute["presentation_fps"])
        self.assertIsNone(absolute["counts"][0]["presented"])
        self.assertEqual(absolute["gpu_ms"]["median"], 7)
        self.right["a"]["samples"][0]["host_present_ns"] = [1, 2]
        save(self.trial / "menu.json", self.right)
        with self.assertRaisesRegex(ValueError, "partial presentation"):
            report.single_report(self.trial)

    def test_direct_header_collection_and_archive(self):
        runner = report.startup
        build = self.trial
        tools = build / "tools"
        tools.mkdir()
        marker = "#define PS5_ARM_OWNER_GRAPHS 2\n#define PS5_ARM_IMAGE_RANGE 0x1000ULL, 1024ULL\n"
        (tools / "arm_native.py").write_text(marker + "native_warm.fallback_paths(")
        warm = tools / "native_warm.py"
        warm.touch()
        (tools / "native_fp.py").write_text("fp::select_ss<{lhs}")
        graph = tools / "native_graph_emit.py"
        graph.write_text("ordinary(pc)")
        header = build / "combined.hpp"
        body = (marker + "#define PS5_ARM_DATA_OFFSETS 1\n"
                "static constexpr uint8_t bytes_0[] = {1};\n"
                "static constexpr Span spans[] = {\n  {1, bytes_0},\n};\n"
                "static constexpr Entry entries[] = {\n  {1, b1},\n};\n")
        header.write_text(body)
        (build / "lib").mkdir()
        for name in ("libFEXCore.a", "libunicorn.a"):
            (build / "lib" / name).write_text("fixture")
        recipe = build / "recipe"
        recipe.write_text("fixture generation arguments")
        (build / "CMakeCache.txt").write_text(
            f"CMAKE_HOME_DIRECTORY:INTERNAL={build}\nCMAKE_BUILD_TYPE:STRING=Release\n"
            f"CMAKE_CXX_COMPILER:FILEPATH=/compiler\nFEX_ROOT:PATH={build}\nUNICORN_ROOT:PATH={build}\n"
            "PS5_CPU:BOOL=ON\nPS5_FEXCORE:BOOL=ON\nPS5_FEX_CHECKED_IR:BOOL=ON\n"
            "PS5_ARM_FIXED_PAGES:BOOL=ON\nPS5_ARM_SERVICE_RESUME:BOOL=ON\n"
            f"PS5_ARM_NATIVE_HEADER:FILEPATH={header}\nPS5_ARM_NATIVE_HEADERS:STRING=\n")
        binary = build / "ps5_live"
        binary.touch()

        def collect():
            with patch.object(runner.bench, "output", return_value="fixture"):
                return runner.context(build, [recipe], recipe=recipe)

        ctx = collect()
        self.assertEqual(ctx["headers"], [runner.bench.digest(header)])
        native = ctx["generated"]
        self.assertIsNone(native["registry"])
        self.assertEqual(native["recipe"], runner.bench.digest(recipe))
        self.assertEqual(native["mode"], "owner-v2")
        path = build / "results.json"
        series = dict(report.load(path), context=ctx)
        save(path, series)
        self.assertEqual(report.single_report(build)["context"], ctx)
        with self.assertRaisesRegex(ValueError, "single native"):
            runner.comparable(ctx, series["revision"])
        for key in ("PS5_ARM_FIXED_PAGES", "PS5_ARM_SERVICE_RESUME"):
            other = dict(ctx, settings=dict(ctx["settings"], **{key: "OFF"}))
            with self.assertRaises(runner.Unmatched):
                runner.check_match(ctx, other, series["revision"], "f"*64, single=True)
        for settings in (dict(PS5_ARM_NATIVE_HEADERS="second"), dict(PS5_ARM_NATIVE_HEADER=""),
                         dict(PS5_ARM_NATIVE_HEADER="relative"), dict(PS5_ARM_NATIVE_HEADER="/a;/b")):
            invalid = dict(ctx, settings=dict(ctx["settings"], **settings))
            save(path, dict(series, context=invalid))
            with self.assertRaises(ValueError):
                report.single_report(build)
        native["registry"] = "9"*64
        save(path, series)
        with self.assertRaisesRegex(ValueError, "identity"):
            report.single_report(build)
        recipe.write_text("")
        with self.assertRaisesRegex(ValueError, "regenerate"):
            collect()
        recipe.write_text("fixture")
        for bad in (body.replace("PS5_ARM_IMAGE_RANGE", "OLD"), body.replace("1024ULL", "0ULL")):
            header.write_text(bad)
            binary.touch()
            with self.assertRaisesRegex(ValueError, "image range"):
                collect()
        header.write_text(body.replace("GRAPHS 2", "GRAPHS 1"))
        binary.touch()
        with self.assertRaisesRegex(ValueError, "graph mode"):
            collect()
        header.write_text(body)
        binary.touch()
        future = binary.stat().st_mtime + 10
        os.utime(warm, (future, future))
        with self.assertRaisesRegex(ValueError, "regenerate"):
            collect()
        (build / "native_registry.hpp").touch()
        with self.assertRaisesRegex(ValueError, "ambiguous"):
            collect()
