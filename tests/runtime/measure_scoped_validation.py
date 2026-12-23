"""Local opt-in cost measurement. Uses generated ELF inputs and standard qualification."""
import argparse
import json
from pathlib import Path
import statistics
import subprocess
import tempfile
import time


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("--calls", type=int, default=500000)
    parser.add_argument("--pairs", type=int, default=10)
    args = parser.parse_args()
    if args.calls < 1000 or args.pairs < 2:
        parser.error("use at least 1000 calls and two pairs")
    root = args.build.resolve()
    with tempfile.TemporaryDirectory() as tmp:
        paths = [Path(tmp) / name for name in ("short", "long")]
        for path, n in zip(paths, (300, 300 + args.calls)):
            subprocess.run([root / "scoped_validation_fixture", path, str(n)], check=True)

        expected = {}

        def launch(path, enabled, warm=False):
            command = [root / "ps5_live", path, "--execute-scoped"]
            if enabled:
                command.append("--validate-runtime")
            start = time.perf_counter_ns()
            p = subprocess.run(command, capture_output=True, timeout=180)
            elapsed = time.perf_counter_ns() - start
            if not warm and b'"qualification_cache": "hit"' not in p.stderr:
                raise RuntimeError("qualification cache miss")
            result = json.loads(p.stdout)
            calls = 303 if path == paths[0] else 303 + args.calls
            if (p.returncode != 1 or result.get("reason") != "unresolved_call" or
                    result.get("service_count") != calls or result != expected.setdefault(path, result)):
                raise RuntimeError(f"unexpected guest outcome: {result}")
            diagnostics = [json.loads(line) for line in p.stderr.splitlines()
                           if line.startswith(b'{"type":"runtime_validation"')]
            if len(diagnostics) != int(enabled) or (enabled and len(diagnostics[0]["history"]) != 256):
                raise RuntimeError("unexpected validation output")
            return elapsed

        for flag in (False, True):
            launch(paths[0], flag, warm=True)
        samples = []
        for i in range(args.pairs):
            pair = {}
            for enabled in ((True, False) if i % 2 else (False, True)):
                # Both inputs end with the same failure and a full history.
                # Subtract the short run to estimate the cost before failure.
                short, long = (launch(p, enabled) for p in paths)
                if long <= short:
                    raise RuntimeError("increase --calls to separate loop time from startup noise")
                pair["enabled" if enabled else "disabled"] = (long - short) / args.calls
            samples.append(pair)
            print(json.dumps(pair), flush=True)
        ratios = [100 * (p["enabled"] / p["disabled"] - 1) for p in samples]
        print(json.dumps(dict(calls=args.calls, pairs=args.pairs, unit="ns_per_call",
                              median_disabled=statistics.median(p["disabled"] for p in samples),
                              median_enabled=statistics.median(p["enabled"] for p in samples),
                              median_paired_change_percent=statistics.median(ratios),
                              min_percent=min(ratios), max_percent=max(ratios))))


if __name__ == "__main__":
    main()
