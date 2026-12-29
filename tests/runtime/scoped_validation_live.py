"""Exercise the real scoped loader, providers and checkpoint retry with generated ELF files."""
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

live, fixture = sys.argv[1:]
validate = "--validate-runtime"
timing_option = "PS5_EXPERIMENT_SCOPED_CPU_TIMING"


def run(image, *options, status=1, slice_trace=None, timing=None, prepare=False):
    env = os.environ.copy()
    env.pop(timing_option, None)
    if timing is not None:
        env[timing_option] = timing
    env.pop("PS5_TRACE_SCOPED_SLICES", None)
    if slice_trace is not None:
        env["PS5_TRACE_SCOPED_SLICES"] = "1"
    mode = "--prepare-session" if prepare else "--execute-scoped"
    result = subprocess.run([live, image, mode, *options],
                            capture_output=True, text=True, timeout=180, env=env)
    outputs = [json.loads(line) for line in result.stdout.splitlines()]
    if outputs and outputs[0].get("reason") == "backend_unqualified":
        print(result.stderr[-2000:], file=sys.stderr)
        sys.exit(77)
    assert result.returncode == status, (result.returncode, outputs, result.stderr[-2000:])
    # The short generated guest has no display commits or progress milestones.
    markers = [s for s in result.stderr.splitlines() if s.startswith("SCOPED_CPU")]
    if timing == "1":
        marker, = markers
        if not marker.startswith("SCOPED_CPU "):
            raise AssertionError("invalid scoped timer record")
        row = json.loads(marker.split(" ", 1)[1])
        summary, = outputs
        fields = {"elapsed_ns", "dispatch_ns", "engine_ns", "residual_ns",
                  "dispatches", "services", "indexed_flips", "chain_flips"}
        if (row.pop("kind") != "summary" or row.keys() != fields or
                any(type(v) is not int or v < 0 for v in row.values()) or
                not 0 < row["engine_ns"] <= row["dispatch_ns"] <= row["elapsed_ns"] or
                row["residual_ns"] != row["elapsed_ns"] - row["dispatch_ns"] or
                not row["dispatches"] or row["services"] != summary["service_count"] or
                row["indexed_flips"] or row["chain_flips"]):
            raise AssertionError("invalid scoped CPU accounting")
    elif markers:
        raise AssertionError("inactive scoped timer emitted a record")
    for line in result.stderr.splitlines():
        if line.startswith("SCOPED_SLICE "):
            match = re.fullmatch(r"SCOPED_SLICE seq=(\d+) thread=0 pc=([1-9]\d*) quantum=100000", line)
            assert slice_trace is not None and match, line
            slice_trace.append(int(match.group(1)))
    reports = [json.loads(line) for line in result.stderr.splitlines()
               if line.startswith('{"type":"runtime_validation"')]
    return outputs, reports


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    guest = root / "guest"
    subprocess.run([fixture, guest, "300"], check=True)
    baseline, disabled = run(guest)
    assert not disabled and len(baseline) == 1
    assert baseline[0]["reason"] == "unresolved_call" and baseline[0]["service_count"] == 303, baseline
    for setting in ("0", "10", "1"):
        if run(guest, timing=setting) != (baseline, disabled):
            raise AssertionError("scoped timing changed terminal state")
    # This guest spins across many quanta without issuing a service.
    spin = root / "spin"
    subprocess.run([fixture, spin, "1500000", "slices"], check=True)
    samples = []
    plain = run(spin)
    if run(spin, timing="1") != plain:
        raise AssertionError("scoped timing changed a multi-quantum dispatch")
    assert run(spin, slice_trace=samples) == plain
    assert samples[:34] == [*range(1, 33), 35, 42], samples
    assert samples[32:] == list(range(35, samples[-1] + 1, 7)), samples
    # Bound a generated service loop by the scoped wall clock. Avoid
    # assertions about elapsed time or throughput on different hosts.
    loop = root / "loop"
    subprocess.run([fixture, loop, "1000000000"], check=True)
    (limited,), disabled = run(loop, "--scoped-seconds", "1")
    assert limited["reason"] == "deadline" and not disabled, limited
    # A scaled guest sleep must advance TSC by the requested guest duration.
    # A longer scaled wait must still stop at the independent host deadline.
    clock = root / "clock"
    divisor = "--guest-clock-divisor"
    subprocess.run([fixture, clock, "100000", "clock"], check=True)
    (sample,), (clock_report,) = run(clock, divisor, "4", validate)
    assert sample["reason"] == "unresolved_call", sample
    before, after = clock_report["current"]["args"][:2]
    assert after - before >= 1596300209 // 10, (before, after)
    (limited,), _ = run(clock, divisor, "32", "--scoped-seconds", "1")
    assert limited["reason"] == "deadline", limited
    run(clock, divisor, "2", "--checkpoint-load", root / "state", status=2)

    checked, (report,) = run(guest, validate)
    assert checked == baseline
    assert report["category"] == "unresolved_import" and report["reason"] == "unresolved_call"
    assert report["event"] == 304 and report["service_count"] == 303
    call = report["current"]
    assert call["nid"] == "BBBBBBBBBBB" and call["module"] == "libc.prx"
    assert call["status"] == "failed" and call["result"] is None and call["args"][0] == 1
    for key in ("guest_pc", "trap_pc", "return_pc"):
        assert call[key] == baseline[0][key] != 0
    assert report["last_provider_error"] is None
    history = report["history"]
    assert [row["args"][1] for row in history] == list(range(256, 0, -1))
    assert [row["event"] for row in history] == list(range(48, 304))
    assert all(row["thread"] == call["thread"] and row["nid"] == "8G2LB+A3rzg" and
               row["status"] == "returned" and row["result"] == 0 for row in history)

    # A checked failure search emits one diagnostic. The second pass saves
    # before the failing event and must not emit a duplicate or persist history.
    state = root / "before.ps5state"
    outputs, (discovered,) = run(guest, validate, "--checkpoint-before-failure",
                                 "--checkpoint-save", state, status=0)
    assert outputs[0] == baseline[0] and outputs[1]["reason"] == "checkpoint_saved"
    assert discovered == report
    restored, (again,) = run(guest, "--checkpoint-load", state, validate)
    assert restored[0]["reason"] == "unresolved_call" and again["current"] == call
    assert again["history"] == []
    assert not report["sleep_progress"]["restored"] and again["sleep_progress"]["restored"]
    assert again["sleep_progress"]["generations"] == []
    unchecked, disabled = run(guest, "--checkpoint-load", state)
    assert unchecked == restored and not disabled

    pending = root / "pending.ps5state"
    run(guest, "--checkpoint-before-import", "BBBBBBBBBBB", "--checkpoint-save", pending, status=0)
    _, (replayed,) = run(guest, "--checkpoint-load", pending, validate)
    saved, = replayed["worker_history"]
    assert saved["gpr_source"] == "saved" and saved["gpr"] is None

    # Same guest layout, but call an implemented provider with a bad callback.
    invalid = root / "invalid"
    subprocess.run([fixture, invalid, "1", "invalid"], check=True)
    outputs, (report,) = run(invalid, validate)
    assert outputs[0]["reason"] == report["reason"] == "invalid_scoped_exit_callback"
    assert report["category"] == "invalid_guest_argument"
    assert report["current"]["nid"] == "8G2LB+A3rzg" and report["current"]["args"][0] == 1
    assert len(report["history"]) == 4
    run(invalid, validate, validate, status=2)

    # A provider can reject an operation long before a terminal failure.
    worker = root / "worker"
    subprocess.run([fixture, worker, "300", "worker"], check=True)
    baseline, disabled = run(worker)
    checked, (report,) = run(worker, validate)
    assert checked == baseline and not disabled and checked[0]["worker_create_errors"] == 1
    assert report["reason"] == "unresolved_call"
    error = report["last_provider_error"]
    assert error["service"] == "scePthreadCreate" and error["result"] == 0x80020016
    assert error["finding"] == "null_thread_output" and error["status"] == "provider_error"
    assert error["event"] < report["history"][0]["event"]

    # Four startup calls, then 64 create/resolve/join triples. Save immediately
    # after creating the first worker to reuse a retired CPU slot.
    tls = root / "tls"
    state = root / "tls.ps5state"
    subprocess.run([fixture, tls, "65", "tls"], check=True)
    (saved,), _ = run(tls, "--checkpoint-save", state, "--checkpoint-after-calls", "197", status=0)
    assert saved["reason"] == "checkpoint_saved" and saved["workers_started"] == 65, saved
    (done,), (report,) = run(tls, "--checkpoint-load", state, validate)
    assert done["reason"] == "unresolved_call" and done["workers_exited"] == 65, done
    assert report["current"]["nid"] == "BBBBBBBBBBB"
    worker, main = [row for row in report["history"] if row.get("service") == "__tls_get_addr"]
    assert worker["thread"] != main["thread"] and worker["result"] != main["result"]
    address = 0x60000000 - 24 + 8  # main FS minus TLS extent plus index offset
    assert main["result"] == address and report["current"]["args"][:4] == [address, address, 77, 0]

    # Both libraries must finish initialization before main can read the
    # snapshot from outer. The two importers use different local suffixes.
    linked = root / "linked"
    subprocess.run([fixture, linked, "1", "dependencies"], check=True)
    (prepared,), _ = run(linked, prepare=True, status=0)
    assert prepared["reason"] == "prepared" and not prepared["executed"] and not prepared["service_count"], prepared
    (done,), (report,) = run(linked, validate)
    assert done["executed"] and done["reason"] == "unresolved_call", done
    assert report["current"]["nid"] == "BBBBBBBBBBB" and report["current"]["args"][:4] == [12, 77, 19, 0], report
    exits = [r for r in report["history"] if r["nid"] == "8G2LB+A3rzg"]
    assert len(exits) == 3 and exits[0]["trap_pc"] == exits[2]["trap_pc"] and exits[2]["result"] == 0
    early, main, outer = [r for r in report["history"] if r.get("service") == "__tls_get_addr"]
    assert early == report["history"][0] and early["result"] == outer["result"]
    assert main["result"] != outer["result"] and main["trap_pc"] == outer["trap_pc"]
    assert outer["return_pc"] // 4096 == exits[2]["return_pc"] // 4096 != main["return_pc"] // 4096

    # Resume inside outer's initializer with inner already initialized.
    state = root / "linked.ps5state"
    run(linked, "--checkpoint-save", state, "--checkpoint-after-calls", "1", status=0)
    (resumed,), (replayed,) = run(linked, "--checkpoint-load", state, validate)
    assert resumed["reason"] == done["reason"] and replayed["current"]["args"] == report["current"]["args"]

    # The same graph under sce_module must reach guest code, including
    # inner's relocated init array and outer's independent TLS template.
    support = root / "support"
    subprocess.run([fixture, support, "1", "dependencies"], check=True)
    for name in ("outer.prx", "inner.prx"):
        (support / "Media/Modules" / name).rename(support / "sce_module" / name)
    (started,), (trace,) = run(support, validate)
    assert started["executed"] and started["reason"] == done["reason"], started
    assert trace["current"]["args"][:4] == [12, 77, 19, 0], trace
    assert trace["history"][0]["service"] == "__tls_get_addr", trace

    # A valid dependency graph can still collide with the scoped heap.
    conflict = root / "conflict"
    subprocess.run([fixture, conflict, "1", "dependency-overlap"], check=True)
    (bad,), _ = run(conflict, prepare=True)
    assert bad["reason"] == "scoped_mapping_overlap" and not bad["executed"] and not bad["service_count"], bad

    # Main passed the TLS pointer in RAX. Replace outer's push rbx and
    # CALL with push rax and JMP, leaving a data address as the return PC.
    library = linked / "Media/Modules/outer.prx"
    original = library.read_bytes()
    malformed = bytearray(original)
    assert malformed[0x1100:0x1105] == bytes.fromhex("53 31 ff ff 15")
    malformed[0x1100:0x1105] = bytes.fromhex("50 31 ff ff 25")
    library.write_bytes(malformed)
    (bad,), (trace,) = run(linked, validate)
    assert bad["reason"] == "invalid_scoped_return" and trace["current"]["return_pc"] == main["result"], bad
    library.write_bytes(original)

    # Point the relocated initializer at its own writable slot. Preparation
    # must reject the transitive dependency without running any guest code.
    inner = linked / "Media/Modules/inner.prx"
    malformed = bytearray(inner.read_bytes())
    malformed[0x8810:0x8818] = malformed[0x8800:0x8808]
    inner.write_bytes(malformed)
    (bad,), _ = run(linked, prepare=True)
    assert bad["reason"] == "invalid_initializer" and not bad["executed"] and not bad["service_count"], bad

    # The first DT_INIT returns -1 after writing private state. Retry the
    # same path, load it twice, then release each reference and load anew.
    plugin = root / "plugin"
    subprocess.run([fixture, plugin, "1", "plugin"], check=True)
    (done,), (report,) = run(plugin, validate)
    assert done["reason"] == "unresolved_call" and report["current"]["nid"] == "BBBBBBBBBBB", report
    # Init=1, function=2, fini=3. Calls to the same symbol on two live
    # handles return 14 and 24. A failed start must leave no dirty state.
    assert report["current"]["args"][:3] == [1122233123, 3 * 14 + 24, 0xffffffff], report

    def results(nid):
        return [row["result"] for row in report["history"] if row["nid"] == nid]

    missing, traversal, invalid, failed, first, duplicate, other, second = results("wzvqT4UqKX8")
    assert missing == traversal == 0x80020002 and invalid == failed == 0x80020008, report
    handles = {first, other, second}
    assert first == duplicate and len(handles) == 3 and all(0 < h < 2**31 for h in handles), report
    absent = 0x80020003
    # Invalid handle, name, optional hook, bare NID, stale before and after
    # reload, and finally the same name with the fresh handle.
    assert results("LwG8g3niqwA") == [absent, 0, absent, 0, 0, absent, absent, 0], report
    assert results("QKd0qM58Qes") == [0, 0, absent, 0, 0], report
    assert results("BNowx2l588E") == [1596300209] * 4, report

    # The same plugin now calls a bundled PRX during DT_INIT. Its provider
    # records init=1, export=2, fini=3 on rollback, normal unload and reload.
    # Neither a malformed root nor a duplicate reference starts it again.
    bundled = root / "plugin-bundled"
    subprocess.run([fixture, bundled, "1", "plugin-bundled"], check=True)
    (done,), (report,) = run(bundled, validate)
    assert done["reason"] == "unresolved_call" and report["current"]["nid"] == "BBBBBBBBBBB", report
    assert report["current"]["args"][:4] == [1122233123, 3 * 14 + 24, 0xffffffff, 123123123], report
    # A transitive export must not become visible on its importer's handle.
    assert results("LwG8g3niqwA")[2] == absent, report
    assert results("BNowx2l588E") == [1596300209] * 4, report

    # A fault between imports must not be attributed to the last provider.
    fault = root / "fault"
    subprocess.run([fixture, fault, "3", "fault"], check=True)
    baseline, disabled = run(fault)
    checked, (report,) = run(fault, validate)
    assert checked == baseline and not disabled
    assert report["category"] == "memory_access" and report["reason"] == "read_unmapped"
    assert report["fault_address"] == 0 and report["current"] is None
    assert report["guest_pc"] == checked[0]["guest_pc"] != 0
    assert report["history"][-1]["status"] == "returned"

    order = report["gpr_order"]
    assert order == ["rax", "rcx", "rdx", "rsp", "rbp", "rsi", "rdi", "r8", "r9", "r11"]
    first, continuing, last, terminal = report["worker_history"][-4:]
    mirrored = 1023 ^ (1 << order.index("rsp")) ^ (1 << order.index("rdi"))
    for width in ("u64", "u32"):
        for prev, row in ((first, continuing), (continuing, last)):
            assert row["gpr"]["previous_event"] == prev["event"]
            masks = row["gpr"][width]
            assert masks == {"zero": 1 << order.index("rdi"), "changed": mirrored,
                             "decrement": mirrored}, masks
        masks = terminal["gpr"][width]
        assert terminal["kind"] == "fault" and terminal["gpr"]["previous_event"] == last["event"]
        assert masks == {"zero": mirrored, "changed": 1023, "decrement": mirrored}, masks

    # The selected backend and the eager checkpoint pass must agree on the countdown.
    preserved = root / "preserved"
    subprocess.run([fixture, preserved, "3", "preserved"], check=True)
    baseline, disabled = run(preserved)
    checked, (observed,) = run(preserved, validate)
    assert checked == baseline and not disabled and observed["fault_address"] == 0
    assert observed["preserved_order"] == ["rbx", "r12", "r13", "r14", "r15"]
    _, (eager,) = run(preserved, validate, "--checkpoint-before-failure",
                      "--checkpoint-save", root / "preserved.ps5state", status=0)
    for evidence in (observed, eager):
        first, continuing, last, terminal = evidence["worker_history"][-4:]
        assert terminal["kind"] == "fault"
        for width in ("u64", "u32"):
            for before, row in ((first, continuing), (continuing, last), (last, terminal)):
                bank = row["preserved"]
                assert bank["previous_event"] == before["event"]
                assert bank[width] == {"changed": 31, "decrement": 31,
                                       "zero": 31 if row is terminal else 0}, bank
            assert continuing["gpr"][width]["changed"] == last["gpr"][width]["changed"] == 0

    timeout = root / "timeout"
    subprocess.run([fixture, timeout, "2000", "timeout"], check=True)
    baseline, disabled = run(timeout)
    checked, (report,) = run(timeout, validate)
    assert checked == baseline and not disabled
    assert report["fault_address"] == 0 and report["reason"] == "read_unmapped"
    before, park, resume, after, stop = report["worker_history"][-5:]
    assert [row["kind"] for row in (before, park, resume, after, stop)] == [
        "read_tsc", "sleep_park", "sleep_resume", "read_tsc", "fault"]
    assert resume["gpr_source"] == "saved" and resume["gpr"] is None
    assert resume["preserved"] is None
    assert after["gpr"]["previous_event"] == park["event"]
    progress = report["sleep_progress"]
    assert progress["native_charges"] is None and progress["checked_retirements"] is None
    worker, = progress["generations"]
    assert worker["generation"] == report["worker_lifecycle"][0]["generation"]
    parked, returned = worker["samples"]
    assert parked["sleep"] == park and returned["sleep"] == resume
    assert not parked["completed"] and returned["completed"]
    assert returned["next_fresh"]["event"] == after["event"]
    assert returned["next_fresh"]["gpr"] == after["gpr"]
    for key in ("dispatches", "budget_exits", "apr_completions", "semaphore_transitions"):
        assert parked[key] == returned[key], key
    assert park["sleep_us"] == resume["sleep_us"] == 2000
    assert park["service_count"] == resume["service_count"]
    assert park["return_pc"] == resume["return_pc"] != 0
    assert after["ticks"] - before["ticks"] >= 1596301
    assert stop["guest_pc"] == report["guest_pc"] == after["return_pc"] + 13
    assert stop["return_pc"] is None and stop["ticks"] is None
