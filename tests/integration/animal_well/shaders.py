"""Serve live shader misses with an explicitly supplied local exporter.

Use `with start(run, exporter, cache) as worker:` around ps5_live, passing
`--realtime-gameplay run/observations`. The guest owns creation of observations
and shader-requests. The worker leaves its private logs and packs under run
so that the published symlinks remain valid for later inspection.
"""

import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile
import time


class Worker:
    def __init__(self, directory, requests):
        self.directory = directory
        self.log = directory / "exporter.log"
        with self.log.open("xb") as log:
            self.process = subprocess.Popen(
                [sys.executable, "-u", "-B", Path(__file__).resolve(), requests, directory],
                cwd=directory, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT,
                start_new_session=True)

    def close(self):
        """Stop polling, cancelling an in-flight export if the guest exited early."""
        (self.directory / "stop").touch()
        try:
            status = self.process.wait(timeout=2)
        except subprocess.TimeoutExpired:
            # The shell exporter launches compiler and verification subprocesses.
            for sig in (signal.SIGTERM, signal.SIGKILL):
                try:
                    os.killpg(self.process.pid, sig)
                except ProcessLookupError:
                    break
                if sig == signal.SIGTERM:
                    time.sleep(0.25)
            self.process.wait()
            return
        if status:
            raise RuntimeError(f"shader worker exited with {status}, see {self.log}")

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()


def start(run, exporter, cache=None):
    """Start before launch. Call close() after guest exit, including on failure.

    run is a fresh test output directory. exporter is a trusted prepared shader
    workspace containing the handoff scripts, tool trees, runs/genuine-restored
    and metal-cache.conf (absolute cache-tools directory and seed cache on the
    first two lines). cache optionally overrides the seed directory. Only a
    private copy is written. No game path or guest launch is needed here.
    """
    run = Path(run).resolve(strict=True)
    source = Path(exporter).resolve(strict=True)
    requests = run / "observations" / "shader-requests"
    if requests.parent.exists() or requests.parent.is_symlink():
        raise FileExistsError(f"expected a fresh gameplay directory: {requests.parent}")
    config = (source / "metal-cache.conf").read_text().splitlines()
    if len(config) < 2 or not all(Path(line).is_absolute() for line in config[:2]):
        raise ValueError(f"invalid metal-cache.conf under {source}")
    tools = Path(config[0]).resolve(strict=True)
    seed = Path(cache if cache is not None else config[1]).resolve(strict=True)
    if not seed.is_dir() or run.is_relative_to(seed):
        raise ValueError(f"invalid shader cache source: {seed}")
    directory = Path(tempfile.mkdtemp(prefix="shader-worker-", dir=run))
    (directory / "runs").mkdir(mode=0o700)
    for name in ("inspect_continuation_export.py", "prepare_live_shader_handoff.py",
                 "regenerate_frame_pack.sh"):
        shutil.copyfile(source / name, directory / name)
    for name in ("apple-toolchain", "compiler-x86-build", "metal-build", "replay",
                 "spirv-tools-build", "runs/genuine-restored"):
        (directory / name).symlink_to((source / name).resolve(strict=True), target_is_directory=True)
    private_cache = directory / "artifact-cache"
    shutil.copytree(seed, private_cache)
    (directory / "metal-cache.conf").write_text(f"{tools}\n{private_cache}\n{requests}\n")
    return Worker(directory, requests)


def _serve(requests, directory):
    os.umask(0o077)
    handled = set()
    stop = directory / "stop"
    while not stop.exists():
        if requests.is_dir():
            for frame in sorted(requests.iterdir()):
                if stop.exists():
                    return
                if (frame in handled or not frame.name.isascii() or not frame.name.isdecimal()
                        or frame.is_symlink() or not (frame / "ready").is_file()):
                    continue
                handled.add(frame)
                log_path = frame / "shader-export.log"
                with log_path.open("xb") as log:
                    result = subprocess.run(
                        [sys.executable, "-B", directory / "prepare_live_shader_handoff.py", frame],
                        stdout=log, stderr=subprocess.STDOUT)
                complete = (result.returncode == 0 and (frame / "export/frame.json").is_file()
                            and (frame / "pack/pack.json").is_file())
                (frame / ("export.ready" if complete else "export.failed")).touch(exist_ok=False)
                print(f"sequence={frame.name} status={result.returncode} complete={complete} log={log_path}")
        time.sleep(0.05)


if __name__ == "__main__":
    _serve(Path(sys.argv[1]), Path(sys.argv[2]))
