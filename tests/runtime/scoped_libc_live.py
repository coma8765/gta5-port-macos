"""Check scheduler results and non-returning libc traps in generated native sessions."""

import sys
from native_service_fixture import run_guest


def check(build, fixture):
    for mode, nid, reason in (
        ("libc-detach", "BBBBBBBBBBB", "unresolved_call"),
        ("libc-assert", "-QgqOT5u2Vk", "guest_assert_failed"),
        ("libc-throw", "W0j6vCxh9Pc", "guest_throw_cpp_error"),
    ):
        info, report = run_guest(build, fixture, mode, reason, nid)
        current = report["current"]
        assert [e["result"] for e in report["history"] if e["nid"] == "L7f7zYwBvZA"] == [0, 4, 4, 4, 4]
        if mode == "libc-detach":
            assert current["args"][:3] == [85, 42, 4], current
        else:
            assert report["category"] == "guest_termination"
            assert current["return_pc"] == info["return_pc"] == 0x80180A
            assert current["args"][:3] == [0xFFFFFFFE, 42, 4]
        assert info.get("terminal_error") == (-2 if mode == "libc-throw" else None)


if __name__ == "__main__":
    check(sys.argv[1], sys.argv[2])
