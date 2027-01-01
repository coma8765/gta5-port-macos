"""Counts at the actual dispatcher, with an independent guest-side comparison log."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def run(live, guest, setting):
    env = dict(os.environ, PS5_CALLBACK_TIMING=setting)
    result = subprocess.run([live, guest, "--execute-scoped", "--validate-runtime"],
                            env=env, capture_output=True, text=True, timeout=120)
    summary = json.loads(result.stdout)
    if summary["reason"] == "backend_unqualified":
        sys.exit(77)
    assert result.returncode == 1 and summary["reason"] == "unresolved_call", summary["reason"]
    assert "ARM_COLD_OWNER admitted=1" in result.stderr
    lines = result.stderr.splitlines()
    validation, = [json.loads(line) for line in lines if line.startswith('{"type":"runtime_validation"')]
    records = [line for line in lines if line.startswith("CALLBACK_")]
    state = summary, validation["current"], validation["history"]
    if setting != "1":
        assert not records
        return state, {}
    header, *records = records
    assert header.startswith("CALLBACK_PROFILE restored=0 steady=0 lost=0 ")
    assert len(records) == 11
    rows = {}
    for record in records:
        assert record.startswith("CALLBACK_TOTAL phase=startup ")
        fields = dict(item.split("=") for item in record.split()[2:])
        family = fields.pop("family")
        assert family not in rows
        rows[family] = row = {k: int(v) for k, v in fields.items()}
        assert not any(row[k] for k in ("cancelled", "pending", "unmatched", "carried"))
        assert row["requests"] == row["completed"] + row["native"]
        assert row["completed"] == row["guest_requests"]
        assert row["prepared"] == row["invocations"] == row["returns"] <= row["slices"]
    return state, rows


with tempfile.TemporaryDirectory() as tmp:
    live, fixture = sys.argv[1:]
    for mode, iterations in (("sort-native", 1), ("sort-effects", 3), ("search", 1), ("core", 1),
                             ("recycle", 65), ("net-plugin", 1)):
        guest = Path(tmp) / mode
        subprocess.run([fixture, guest, str(iterations), mode], check=True)
        baseline, _ = run(live, guest, "0")
        state, rows = run(live, guest, "1")
        assert state == baseline, mode
        if mode.startswith("sort-"):
            effects = mode == "sort-effects"
            # Stable merges of [2,0,3,1]. The comparator appends both input
            # keys on every call. A correct permutation alone cannot pass.
            pairs = [(2, 0), (3, 1), (0, 1), (2, 1), (2, 3)] if effects else []
            word = 0
            for left, right in pairs:
                word = word * 16 + left * 4 + right
            assert state[1]["args"][:2] == [word, len(pairs)]
            sort = rows["qsort"]
            assert sort["requests"] == iterations
            assert sort["native"] == (0 if effects else iterations)
            assert sort["invocations"] == iterations * len(pairs)
        elif mode == "search":
            search = rows["bsearch"]
            assert (search["requests"], search["native"], search["invocations"]) == (2, 1, 1)
            assert state[1]["args"][0] == 2
        elif mode == "core":
            once = rows["once"]
            assert (once["requests"], once["native"], once["invocations"]) == (3, 1, 2)
        elif mode == "recycle":
            assert rows["thread_entry"]["invocations"] == rows["thread_exit"]["native"] == iterations
        else:
            assert rows["initialize"]["invocations"] == 2
            assert rows["finalize"]["invocations"] == 3
            assert rows["notification"]["invocations"] == 2
