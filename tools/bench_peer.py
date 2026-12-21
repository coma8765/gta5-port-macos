#!/usr/bin/env python3
"""Run a cooperating job alongside other peers while benchmarks have exclusive use.

    python3 tools/bench_peer.py --wait 300 -- cmake --build build --parallel 4

Use for foreground builds and captures. Leave benchmark launchers unwrapped.
On contention, return 75 without starting the command once the wait expires.
"""
import argparse
import math
import subprocess
import sys

if __package__:
    from . import ssh_bench
else:
    import ssh_bench


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--wait", type=float, default=0, metavar="SECONDS",
                        help="maximum time to wait for a benchmark (default 0)")
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args(argv)
    if not math.isfinite(args.wait) or args.wait < 0:
        parser.error("--wait must be finite and nonnegative")
    command = args.command
    if command[:1] == ["--"]:
        command = command[1:]
    if not command:
        parser.error("provide a command after --")
    with ssh_bench.host_lock(shared=True, wait=args.wait) as lease:
        # The foreground child retains the same lease if this wrapper dies.
        result = subprocess.run(command, pass_fds=(lease.fileno(),))
        return result.returncode if result.returncode >= 0 else 128 - result.returncode


if __name__ == "__main__":
    sys.exit(main())
