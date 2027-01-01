"""Shared generated guest invariants, independent of the launcher."""
import sys
from native_service_fixture import run_guest


def check_plugin(report, *, bundled=False):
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
    if bundled:
        # Support PRX init, call and fini run once even on failed startup.
        assert report["current"]["args"][3] == 123123123, report


def check(build, fixture):
    info, report = run_guest(build, fixture, "agc-multi")
    assert info["retired_submissions"] == info["retired_releases"] == 3
    assert report["current"]["args"][:4] == [0x11000100, 0x02480203, 99, 4]
    assert [event["nid"] for event in report["history"][-6:]] == [
        "6nths4DHNrs", "AAeX-U5-P3M", "vieBRwlh1Lw", "6UzEidRZwkg", "+T8Xo6LtFJI", "HF3YllT3mXU"]
    # No prior reservation. The selected address must replace the hint
    # and support the same CPU writes and subsequent GPU releases.
    placed, aligned = run_guest(build, fixture, "agc-multi", iterations=3)
    assert placed["retired_submissions"] == placed["retired_releases"] == 3
    assert aligned["current"]["args"][:4] == report["current"]["args"][:4]
    mapping, = [r for r in aligned["history"] if r["nid"] == "L-Q3LEjIbgA"]
    assert mapping["args"][3] == 0 and mapping["result"] == 0, mapping

    rejected, _ = run_guest(build, fixture, "agc-multi", "unsupported_submit_packet", "6UzEidRZwkg", iterations=2)
    assert rejected["retired_submissions"] == rejected["retired_releases"] == 0

    _, clock = run_guest(build, fixture, "kernel-clock")
    calls = [e for e in clock["history"] if e["nid"] == "lLMT9vJAck0"]
    assert [(e["args"][0], e["result"]) for e in calls] == [(15, 0), (3, 0xffffffff)], calls
    result, nanos = clock["current"]["args"][:2]
    assert result == 0xffffffff and 0 <= nanos < 1_000_000_000, clock

    _, ordinary = run_guest(build, fixture, "search")
    assert ordinary["current"]["args"][0] == 2, ordinary
    _, tail = run_guest(build, fixture, "search-tail")
    assert tail["current"]["args"][:3] == [8, 0, 0], tail
    comparisons = [e for e in tail["history"] if e["nid"] == "Ovb2dSJOAuE"]
    assert len(comparisons) == 4 and all(e["status"] == "returned" for e in comparisons), comparisons

    info, address = run_guest(build, fixture, "address-wait")
    assert info["workers_started"] == info["workers_exited"] == 1
    calls = [r for r in address["history"] if r["nid"] == "04AjkP0jO9U"]
    assert [(r["thread"], r["args"][1], r["result"]) for r in calls] == [
        (0, 2, None), (1, 3, 0), (0, 2, 0), (0, 2, 0)], calls

    # Initializers and the executable must resolve their own module's TLS.
    _, linked = run_guest(build, fixture, "dependencies")
    assert linked["current"]["args"][:4] == [12, 77, 19, 0]
    init, main, outer = [row for row in linked["history"] if row.get("service") == "__tls_get_addr"]
    assert init["result"] == outer["result"] != main["result"]
    assert init["trap_pc"] == outer["trap_pc"] == main["trap_pc"]

    _, reopened = run_guest(build, fixture, "reopen-dependency")
    assert reopened["current"]["args"][:4] == [12, 77, 19, 0]
    init, dynamic, main, static = [row["result"] for row in reopened["history"]
                                   if row.get("service") == "__tls_get_addr"]
    assert init == dynamic == static != main

    # The outer constructor sees one initialized allocation plus inner's
    # result (12). Main still sees just one initialization after _init_env.
    _, early = run_guest(build, fixture, "heap-dependency")
    assert early["current"]["args"][:5] == [13, 77, 19, 0, 1], early
    order = [row["nid"] for row in early["history"]]
    assert order.index("gQX+4GDQjpM") < order.index("bzQExy189ZI")

    _, plugin = run_guest(build, fixture, "plugin-bundled")
    check_plugin(plugin, bundled=True)


if __name__ == "__main__":
    check(sys.argv[1], sys.argv[2])
