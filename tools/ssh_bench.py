#!/usr/bin/env python3
"""Run repeatable offscreen Metal benchmarks on an Apple silicon Mac over SSH."""
import argparse
import fcntl
import hashlib
import json
import math
import os
from pathlib import Path
import re
import shlex
import shutil
import stat
import statistics
import struct
import subprocess
import sys
import tarfile
import tempfile
import time
import zlib

BUSY = 75
HOST_LOCK = Path("/tmp") / f"ps5-live-benchmark-{os.getuid()}.lock"
BLACK = "875500e4445f5bd9ff4efe7d2d4b74b116cb61964f6b7304fafe72471c925f58"
MENU = "e7b5410b7f7c214510f4e9a35c007c8e3427ecc67e138af3841cc97d17c5ec40"
INTRO = "e62226092c9a57e85584300ef312ba34a98ab5fcc7a22cf7beb51563b93e1f9a"
CHECKPOINTS = {1: BLACK, 21: BLACK, 962: INTRO, 963: MENU}
# The M1 Pro produces a second exact RGBA pair. Do not mix reference sets.
M1_INTRO = "3c356e1178cb630a942c19b21b6be7467a431f6edafc8df54f253d3cef4ce2c2"
M1_MENU = "e8dc4f9f81c7d11b68b7a8e125368738007dd92ac174870a1d125e83f4a105ad"


def check_samples(actual):
    expected = {k: CHECKPOINTS[k] for k in actual}
    if actual.get(962) == M1_INTRO:
        expected[962] = M1_INTRO
        if 963 in expected:
            expected[963] = M1_MENU
    for seq, value in expected.items():
        require(actual[seq] == value, f"frame {seq} differs")


def require(ok, message):
    if not ok:
        raise ValueError(message)


def output(*cmd):
    return subprocess.check_output(cmd, text=True).strip()


def digest(path):
    h = hashlib.sha256()
    with path.open("rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def save(path, data):
    path.write_text(json.dumps(data, indent=2, allow_nan=False) + "\n")


def bundle(build, dest):
    """Stage just this build's launcher, qualification commands and dependencies."""
    build = build.resolve()
    src = Path(__file__).resolve().parents[1]
    cache = dict(re.findall(r"^(\w+):\w+=(.*)$", (build / "CMakeCache.txt").read_text(), re.M))
    require(cache["CMAKE_BUILD_TYPE"] == "Release" and cache.get("PS5_SSH_BENCH") == "ON"
            and Path(cache["CMAKE_HOME_DIRECTORY"]).resolve() == src, "need a local PS5_SSH_BENCH Release build")
    ndk = Path(cache["FIXTURE_LLVM"])
    ctest = Path(cache["CMAKE_CTEST_COMMAND"])
    dest.mkdir()
    (dest / "bin").mkdir()
    shutil.copy2(ctest, dest / "bin/ctest")
    shutil.copy2(ndk / "ld.lld", dest / "bin/ld.lld")
    # The Darwin NDK lld resolves its private libraries via @loader_path/../lib64.
    for lib in ("libc++.1.dylib", "libc++abi.1.dylib", "libxml2.2.9.10.dylib"):
        path = ndk.parent / "lib64" / lib
        if path.exists():
            (dest / "lib64").mkdir(exist_ok=True)
            shutil.copy2(path, dest / "lib64" / lib)
    for name in (build / "ssh-controls.txt").read_text().strip().split(":") + ["ps5_rosetta_helper"]:
        require(re.fullmatch(r"\w+", name), "bad control name")
        shutil.copy2(build / name, dest / name)
    shutil.copytree(build / "fixtures", dest / "fixtures")
    from runpy import run_path
    script = src / "tests/cpu/serialized.py"
    controls = run_path(str(script))["CONTROLS"]
    tests = json.loads(output(ctest, "--test-dir", build, "--show-only=json-v1"))["tests"]
    lines = []
    scripts = {script, src / "tests/content/parity.py", src / "tests/integration/preflight.py"}
    for test in tests:
        if test["name"] not in controls:
            continue
        args = []
        for arg in test["command"]:
            p = Path(arg)
            if p == ndk:
                arg = "${CMAKE_CURRENT_LIST_DIR}/bin"
            elif p.name.startswith("python3"):
                arg = "/usr/bin/python3"
            elif p.is_absolute():
                if p.suffix == ".py":
                    scripts.add(p)
                    rel = p.relative_to(src)
                else:
                    rel = p.relative_to(build)
                arg = "${CMAKE_CURRENT_LIST_DIR}/" + str(rel)
            args.append(json.dumps(arg))
        lines.append('add_test("' + test["name"] + '" ' + " ".join(args) + ")")
    require(len(lines) == len(controls), "incomplete CTest control set")
    for script in scripts:
        target = dest / script.relative_to(src)
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(script, target)
    (dest / "CTestTestfile.cmake").write_text("\n".join(lines) + "\n")


def stage_inputs(args, dest):
    if args.prepare:
        bundle(args.prepare, dest / "runner")
    if args.image:
        shutil.copyfile(args.image, dest / "input.ffpfsc")
    if args.shaders:
        index = json.loads((args.shaders / "index.json").read_text())
        require(index["version"] == 2 and index["sources"], "expected a v2 shader index")
        for i, row in enumerate(index["sources"]):
            base = Path(row["frame_directory"])
            target = dest / "shaders" / str(i)
            target.mkdir(parents=True)
            for item in ("frame.ps5s", "draw70-storage-proof.json", "export", "pack"):
                path = base / item
                if item == "draw70-storage-proof.json" and not path.exists():
                    continue
                require(path.exists(), f"missing {path}")
                for f in path.rglob("*") if path.is_dir() else [path]:
                    if f.is_file() and f.suffix in {".ps5s", ".spv", ".metal", ".metallib", ".json"}:
                        to = target / f.relative_to(base)
                        to.parent.mkdir(parents=True, exist_ok=True)
                        shutil.copyfile(f, to)
            row["frame_directory"] = str(i)
        save(dest / "shaders/index.json", index)


def relocate(build):
    path = build / "CTestTestfile.cmake"
    path.write_text(path.read_text().replace("${CMAKE_CURRENT_LIST_DIR}", str(build.resolve())))


def receive(root, stream):
    """Never unpack links or overwrite an existing image or shader library."""
    with tempfile.TemporaryDirectory(dir=root) as tmp:
        stage = Path(tmp)
        with tarfile.open(fileobj=stream, mode="r|gz") as archive:
            for member in archive:
                path = Path(member.name)
                require(member.isfile() and not path.is_absolute() and ".." not in path.parts
                        and path.parts[0] in {"runner", "shaders", "input.ffpfsc"}, "invalid bundle entry")
                target = stage / path
                target.parent.mkdir(parents=True, exist_ok=True)
                with target.open("xb") as f:
                    shutil.copyfileobj(archive.extractfile(member), f)
                target.chmod(0o700 if member.mode & 0o111 else 0o600)
        for name in ("input.ffpfsc", "shaders"):
            if (stage / name).exists():
                require(not (root / name).exists(), f"{name} already exists, omit it or use another root")
        index = stage / "shaders/index.json"
        if index.exists():
            doc = json.loads(index.read_text())
            for i, row in enumerate(doc["sources"]):
                row["frame_directory"] = str(root / "shaders" / str(i))
            save(index, doc)
        for name in ("input.ffpfsc", "shaders"):
            if (stage / name).exists():
                (stage / name).rename(root / name)
        if (stage / "runner").exists():
            release = Path(tempfile.mkdtemp(prefix="release-", dir=root))
            (stage / "runner").rename(release / "binroot")
            relocate(release / "binroot")
            pointer = stage / "current"
            pointer.symlink_to(release.name + "/binroot")
            pointer.replace(root / "ssh-current")


def unique_pngs(run, width=3840, height=2160):
    """Convert existing checkpoints and changed gameplay readbacks after timing."""
    files = [(int(p.stem), p) for p in (run / "samples").glob("*.rgba")]
    files += [(int(p.parent.name), p) for p in (run / "observations").glob("*/selected-flip.rgba")]
    folder = run / "unique"
    folder.mkdir()
    seen = {}

    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data))

    for seq, path in sorted(files):
        require(path.stat().st_size == 4 * width * height, "wrong RGBA extent")
        data = path.read_bytes()
        key = hashlib.sha256(data).hexdigest()
        if key in seen:
            continue
        seen[key] = seq
        pitch = 4 * width
        rows = b"".join(b"\x00" + data[i:i+pitch] for i in range(0, len(data), pitch))
        header = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
        (folder / f"{seq:06}.png").write_bytes(
            b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header)
            + chunk(b"IDAT", zlib.compress(rows, 1)) + chunk(b"IEND", b""))
    save(folder / "index.json", seen)
    return len(seen)


def window(frames, first, last, deadline):
    measured = frames[first-1:last]

    def completed(f):
        return max(f["guest_ret_ns"], f["retire_ns"])

    ms = [(completed(f) - completed(prev)) / 1e6
          for f, prev in zip(measured, frames[first-2:last-1])]

    def stats(values):
        return dict(mean_ms=statistics.mean(values), p50_ms=statistics.median(values),
                    p95_ms=sorted(values)[math.ceil(len(values) * .95) - 1])

    phases = {k[:-3]: stats([f[k] / 1000 for f in measured])
              for k in measured[0] if k.endswith("_us")}
    # Commit-to-completion is an in-flight interval and can include queue idle time.
    if all("join_ns" in f for f in measured):
        overlap = [max(0, min(f["join_ns"], f["gpu_complete_ns"])
                       - max(f["guest_ret_ns"], f["gpu_commit_ns"])) / 1e6 for f in measured]
        phases["cross_frame_in_flight"] = stats(overlap)
    return dict(first=first, last=last, frames=len(ms), fps=1000 / statistics.mean(ms),
                within_ms=deadline, within_count=sum(t <= deadline for t in ms),
                phases=phases, **stats(ms))


def score(run, mode, args, *, peak_peers=None):
    terminal = json.loads((run / "stdout.log").read_text())
    require(terminal["executed"] is True and terminal["source_unchanged"] is True
            and terminal["submissions_returned"] == args.frames
            and terminal["reason"] == "live_frame_limit", "incomplete live execution")
    frames, helpers, batches, blocks = [], [], [], []
    for line in (run / "stderr.log").read_text().splitlines():
        require(not line.startswith(("FEX_REPLAY ", "FEX_COVERAGE ")), "diagnostic execution is unscored")
        if line.startswith("RT_FRAME "):
            frames.append(json.loads(line[9:]))
        if line.startswith("arm64_batches="):
            batches.append({k: int(v) for k, v in re.findall(r"(arm64_\w+)=(\d+)", line)})
        if line.startswith("native_block_iterations="):
            blocks.append({k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", line)})
        if line.startswith("rosetta_translated="):
            helpers.append(dict((k, int(v)) for k, v in re.findall(r"(rosetta_\w+)=(\d+)", line)))
    require(len(frames) == args.frames, "wrong frame count")
    if mode == "rosetta":
        require(helpers and all(h["rosetta_translated"] == 1 and h["rosetta_failures"] == 0
                                for h in helpers), "unverified Rosetta helper")
    else:
        require(not helpers, "unexpected Rosetta helper")
    # A legacy native runner can predate batching counters. Explicit
    # feature comparisons must prove which acceleration paths were enabled.
    if blocks:
        require(bool(batches), "native blocks without ARM64 batching")
        required = {"native_block_iterations", "native_string_bytes", "plain_instruction_hits"}
        require(all(required <= b.keys() for b in blocks), "incomplete native block counters")
    if mode in ("unbatched", "rosetta"):
        require(not batches and not blocks, "unexpected ARM64 acceleration")
    if mode in ("batched", "blocks") or batches:
        required = {"arm64_hits", "arm64_misses", "arm64_blocks", "arm64_bytes", "arm64_instructions"}
        require(batches and all(b.get("arm64_batches") == 1 and required <= b.keys() for b in batches),
                "missing ARM64 batching marker")
        if mode != "native":
            require(bool(blocks) == (mode == "blocks"), "wrong native block mode")
    synchronous = "--sync-gpu" in getattr(args, "custom_args", ())
    has_split_metrics = any("gpu_split" in f for f in frames)
    if synchronous or has_split_metrics:
        for f in frames:
            split = f.get("gpu_split")
            overlap, prefix = f.get("gpu_overlap_us", -1), f.get("prefix_encode_us", -1)
            require(type(split) is bool and 0 <= overlap <= prefix <= f["encode_us"]
                    and (split or prefix == 0) and not (synchronous and split),
                    "inconsistent asynchronous GPU timing")
    custom = getattr(args, "custom_args", ())
    optimized = "--no-worker-optimizations" not in custom
    if not optimized or any("worker_optimizations" in f for f in frames):
        require(all(f.get("worker_optimizations") is optimized for f in frames),
                "wrong realtime worker mode")
    explicit = "--cross-frame" in custom or "--experimental-frame-lag=1" in custom
    zero = "--experimental-frame-lag=0" in custom
    reports_lag = any("frame_lag" in f for f in frames)
    cross = explicit or (reports_lag and not synchronous and not zero)
    if reports_lag or zero or "--experimental-frame-lag=1" in custom:
        require(not (cross and (synchronous or zero)) and all(
            type(f.get("frame_lag")) is int and f["frame_lag"] == int(cross) for f in frames),
            "wrong frame lag")
    previous, retired, ticket, deferred = 0, 0, 0, 0
    for seq, f in enumerate(frames, 1):
        early = f.get("cross_frame", False)
        require(type(early) is bool and retired <= f["submit_ns"], "unordered GPU retirement")
        if cross or "join_ns" in f:
            require(f["submit_ns"] <= f.get("join_ns", -1) <= f["retire_ns"], "invalid GPU join")
        if early:
            require(cross and seq < args.frames and f["submit_ns"] <= f["guest_ret_ns"]
                    < f["join_ns"] <= f["retire_ns"], "unexpected deferred frame")
            deferred += 1
        else:
            require(f["retire_ns"] <= f["guest_ret_ns"], "unverified synchronous frame")
        retired = f["retire_ns"]
        require(f["sequence"] == seq and f["queue"] == frames[0]["queue"] > 0
                and f["ticket"] > ticket and f["slot"] in (0, 1) and f["gpu_us"] > 0
                and f["origin"] == "live" and f["backend"] == "metal"
                and f["status"] == "gpu_completed" and f["output_reused"] is False
                and f["clock"] == "monotonic" and previous <= f["resume_ns"] <= f["submit_ns"]
                <= f["gpu_commit_ns"] < f["gpu_complete_ns"] <= f["retire_ns"],
                f"unverified frame {seq}")
        previous, ticket = f["guest_ret_ns"], f["ticket"]
    require(not cross or args.frames == 1 or deferred, "no cross-frame progress")
    samples = {seq: digest(run / "samples" / f"{seq}.rgba") for seq in CHECKPOINTS if seq <= args.frames}
    check_samples(samples)
    windows = {"warm": window(frames, args.warmup + 1, len(frames), args.within_ms)}
    if len(frames) >= 965:
        windows["post_menu"] = window(frames, 965, len(frames), args.within_ms)
    result = dict(mode=mode, frame_lag=int(cross), cross_frame_count=deferred, windows=windows, samples=samples,
                  helpers=helpers, batches=batches, blocks=blocks,
                  nonblack=sum(f["nonblack_pixels"] > 0 for f in frames))
    if has_split_metrics:
        result["gpu_split_frames"] = sum(f["gpu_split"] for f in frames)
    if args.capture_unique:
        result["unique_images"] = unique_pngs(run)
    if peak_peers is not None:
        result["peak_other_runners"] = peak_peers
        if peak_peers:
            print(f"WARNING {run.name} concurrent timing, up to {peak_peers} other ps5_live processes",
                  flush=True)
    save(run / "summary.json", result)
    return result


def modes(backend, runs):
    order = {"both": ["native", "rosetta"],
             "features": ["unbatched", "batched", "blocks"]}.get(backend, [backend])
    for i in range(runs):
        yield from (order if i % 2 == 0 else reversed(order))


def preflight():
    require(output("uname", "-m") == "arm64", "requires an Apple silicon Mac")
    require("AC Power" in output("pmset", "-g", "batt"), "connect server to AC power")
    require("lowpowermode 1" not in " ".join(output("pmset", "-g").split()), "disable low power mode")
    require(shutil.disk_usage(".").free > 4 * 1024**3, "insufficient server space")
    if subprocess.run(["pgrep", "-x", "ps5_live"], stdout=subprocess.DEVNULL).returncode != 1:
        print("BUSY: another ps5_live process may affect timing. No run started.", file=sys.stderr)
        raise SystemExit(BUSY)


def live_command(root, build, run, mode, args):
    cmd = [build / "ps5_live", root / "input.ffpfsc", "--execute-launch"]
    options = {"rosetta": "--experimental-rosetta",
               "batched": "--experimental-arm64-batching",
               "unbatched": "--unset-experimental-arm64-batching",
               "blocks": "--experimental-native-blocks"}
    if mode in options:
        cmd.append(options[mode])
    cmd += ["--shader-library", root / "shaders", "--headless-audio",
            "--realtime-gameplay", run / "observations", "--realtime-frames", str(args.frames),
            "--realtime-samples", run / "samples"]
    if args.frames > 963:
        cmd.append("--benchmark-record" if args.capture_unique else "--benchmark-advance")
    return cmd + args.custom_args


def sample_load(pid):
    # Keep process names private. Only record aggregate usage and the number
    # of other live runners, including those started after preflight.
    other_cpu, peers = 0.0, 0
    for row in output("ps", "-A", "-o", "pid=,pcpu=,comm=").splitlines():
        process, cpu, *command = row.split(None, 2)
        if int(process) != pid:
            other_cpu += float(cpu)
            if command and Path(command[0]).name == "ps5_live":
                peers += 1
    return dict(time=time.time(), load=os.getloadavg(), other_cpu=other_cpu, other_runners=peers)


def live_environment():
    # Legacy runners predate explicit block selection. Keep their original argv.
    return dict(os.environ, PS5_FEX_AUTO="0")


def measure(root, build, run, mode, args, lock, lease):
    preflight()
    run.mkdir()
    cmd = live_command(root, build, run, mode, args)
    peak_peers = 0
    save(run / "context.json", dict(command=list(map(str, cmd)), power=output("pmset", "-g"),
                                    thermal=output("pmset", "-g", "therm")))
    with (run / "stdout.log").open("w") as out, (run / "stderr.log").open("w") as err, \
            (run / "load.jsonl").open("w") as log:
        with subprocess.Popen(cmd, cwd=run, stdin=subprocess.DEVNULL, stdout=out, stderr=err,
                              env=live_environment(), pass_fds=(lock.fileno(), lease.fileno())) as proc:
            while proc.poll() is None:
                sample = sample_load(proc.pid)
                peak_peers = max(peak_peers, sample["other_runners"])
                print(json.dumps(sample), file=log, flush=True)
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    pass
    (run / "exit.txt").write_text(str(proc.returncode))
    (run / "thermal.txt").write_text(output("pmset", "-g", "therm"))
    require(proc.returncode == 0, f"runner exited {proc.returncode}, see {run}")
    return score(run, mode, args, peak_peers=peak_peers)


def host_lock(*, shared=False, wait=0):
    """Exclusive, fail-fast benchmark lease or a shared background job lease."""
    require(math.isfinite(wait) and wait >= 0, "invalid host lock wait")
    # A fixed local namespace also covers SSH sessions with a different TMPDIR.
    # Never unlink or replace this inode. Closing the last inherited descriptor
    # releases the lease even after an interrupted or detached launcher.
    fd = os.open(HOST_LOCK, os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW | os.O_NONBLOCK, 0o600)
    try:
        info = os.fstat(fd)
        require(stat.S_ISREG(info.st_mode) and info.st_uid == os.getuid()
                and not info.st_mode & 0o077 and info.st_nlink == 1,
                "expected a private owned benchmark lock file")
        mode = fcntl.LOCK_SH if shared else fcntl.LOCK_EX
        deadline = time.monotonic() + wait
        while True:
            try:
                fcntl.flock(fd, mode | fcntl.LOCK_NB)
                break
            except BlockingIOError:
                remaining = deadline - time.monotonic()
                if remaining > 0:
                    # Retry once after the last sleep in case the lease
                    # was released during that final interval.
                    time.sleep(min(remaining, 0.25))
                    continue
                print("BUSY: incompatible host benchmark lease", file=sys.stderr, flush=True)
                raise SystemExit(BUSY)
        # A queued peer must never launch on a stale or replaced inode.
        require(os.path.samestat(info, os.lstat(HOST_LOCK)), "benchmark lock replaced")
        return os.fdopen(fd, "r+b", buffering=0)
    except BaseException:
        os.close(fd)
        raise


def acquire(root):
    lock = (root / ".lock").open("a+")
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        lock.seek(0)
        print("BUSY: parallel benchmark refused, active run:", lock.read(240) or "server locked",
              file=sys.stderr, flush=True)
        lock.close()
        raise SystemExit(BUSY)
    lock.truncate(0)
    print("preparing", os.getpid(), file=lock, flush=True)
    return lock


def execute(root, folder, args, lock, lease):
    build = (root / "ssh-current").resolve() if (root / "ssh-current").exists() else root
    os.environ["PATH"] = f"{build}/bin:/usr/bin:/bin:/usr/sbin:/sbin"
    os.environ["PYTHONDONTWRITEBYTECODE"] = "1"
    record = dict(cpu=output("sysctl", "-n", "machdep.cpu.brand_string"), os=output("sw_vers"),
                  runner=digest(build / "ps5_live"), image=digest(root / "input.ffpfsc"),
                  shaders=digest(root / "shaders/index.json"), results=[])
    if args.backend in ("both", "rosetta"):
        record["helper"] = digest(build / "ps5_rosetta_helper")
        require(output("arch", "-x86_64", "/usr/sbin/sysctl", "-n", "sysctl.proc_translated") == "1",
                "Rosetta 2 required on the server")
    for i, mode in enumerate(modes(args.backend, args.runs), 1):
        name = f"{i:03}-{mode}"
        print(name, "starting", flush=True)
        result = measure(root, build, folder / name, mode, args, lock, lease)
        record["results"].append(result)
        save(folder / "results.json", record)
        for key, w in result["windows"].items():
            for phase in ("unicorn", "gpu"):
                if phase in w["phases"]:
                    stats = w["phases"][phase]
                    label = "CPU" if phase == "unicorn" else "GPU"
                    print(f"{name} {key} {label} mean {stats['mean_ms']:.3f} ms, p95 {stats['p95_ms']:.3f} ms")
            if result["cross_frame_count"]:
                metrics = w["phases"]["cross_frame_in_flight"]
                print(f"{name} {key} cross-frame in-flight mean {metrics['mean_ms']:.3f} ms, "
                      f"p95 {metrics['p95_ms']:.3f} ms")
            print(f"{name} {key} {w['fps']:.2f} FPS, mean {w['mean_ms']:.2f} ms, "
                  f"p95 {w['p95_ms']:.2f} ms, {w['within_count']}/{w['frames']} "
                  f"within {args.within_ms:g} ms", flush=True)


def server(args, source):
    os.umask(0o077)
    root = Path.home() / args.root
    root.mkdir(exist_ok=True, mode=0o700)
    require(not root.is_symlink() and root.stat().st_uid == os.getuid()
            and not root.stat().st_mode & 0o077, "need a private owned benchmark directory")
    os.chdir(root)
    with acquire(root) as lock, host_lock() as lease:
        if args.prepare or args.image or args.shaders:
            receive(root, sys.stdin.buffer)
            print("Prepared", root, flush=True)
        if args.prepare_only:
            return 0
        preflight()
        (root / "runs").mkdir(exist_ok=True)
        folder = Path(tempfile.mkdtemp(dir=root / "runs", prefix=time.strftime("%Y%m%d-%H%M%S-")))
        lock.truncate(0)
        print(folder, file=lock, flush=True)
        print("Remote results", folder, flush=True)
        worker = folder / "ssh_bench.py"
        worker.write_bytes(source)
        save(folder / "args.json", dict(vars(args), prepare=None, image=None, shaders=None))
        with (folder / "bench.log").open("w") as log:
            task = subprocess.Popen(["caffeinate", "-i", "/usr/bin/python3", "-B", worker,
                                     "--worker", str(lock.fileno()), str(lease.fileno())], stdin=subprocess.DEVNULL,
                                    stdout=log, stderr=subprocess.STDOUT, start_new_session=True,
                                    pass_fds=(lock.fileno(), lease.fileno()))
        if args.detach:
            return 0
        with (folder / "bench.log").open() as log:
            while task.poll() is None:
                print(log.read(), end="", flush=True)
                time.sleep(1)
            print(log.read(), end="", flush=True)
        return task.returncode


def worker(fd, lease_fd):
    folder = Path(__file__).parent
    args = argparse.Namespace(**json.loads((folder / "args.json").read_text()))
    status = folder / "status"
    status.write_text("running\n")
    try:
        with os.fdopen(fd, "a") as lock, os.fdopen(lease_fd, "r+b") as lease:
            execute(folder.parent.parent, folder, args, lock, lease)
    except BaseException:
        status.write_text("failed\n")
        raise
    status.write_text("complete\n")


def parse(argv):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("host", help="SSH destination, e.g. user@host or an SSH config alias")
    p.add_argument("-p", "--port", type=int)
    p.add_argument("--root", default="awbench", help="private directory name under remote home")
    p.add_argument("--prepare", type=Path, metavar="BUILD", help="install a portable Release build")
    p.add_argument("--custom-args", type=shlex.split, default=[], metavar="ARGS",
                   help="extra ps5_live runtime arguments for every mode")
    p.add_argument("--custom-build-args", type=shlex.split, metavar="ARGS",
                   help="configure and build --prepare locally, separating CMake configure and build options with --")
    p.add_argument("--image", type=Path, help="seed an absent remote game image")
    p.add_argument("--shaders", type=Path, help="seed a v2 shader library")
    p.add_argument("--prepare-only", action="store_true")
    p.add_argument("--backend", choices=["both", "native", "rosetta", "features", "unbatched", "batched", "blocks"], default="both")
    p.add_argument("--runs", type=int, default=1, help="repetitions per backend, alternating order")
    p.add_argument("--frames", type=int, default=1803)
    p.add_argument("--warmup", type=int, default=30)
    p.add_argument("--within-ms", type=float, default=33)
    p.add_argument("--capture-unique", action="store_true", help="export distinct RGBA readbacks as PNG")
    p.add_argument("--detach", action="store_true", help="print the remote run path and disconnect")
    a = p.parse_args(argv)
    if not re.fullmatch(r"[a-zA-Z0-9_][\w.:-]*(?:@[a-zA-Z0-9_][\w.:-]*)?", a.host):
        p.error("invalid SSH destination")
    if not re.fullmatch(r"[a-zA-Z0-9][a-zA-Z0-9_.-]*", a.root):
        p.error("invalid directory name")
    if a.port is not None and not 1 <= a.port <= 65535:
        p.error("invalid port")
    if not 1 <= a.warmup < a.frames <= 1803 or a.runs < 1 or not 0 < a.within_ms < math.inf:
        p.error("require 1 <= warmup < frames <= 1803, positive runs and finite positive deadline")
    if a.prepare_only and not (a.prepare or a.image or a.shaders):
        p.error("specify --prepare, --image or --shaders")
    if a.custom_build_args is not None and not a.prepare:
        p.error("--custom-build-args requires --prepare BUILD")
    reserved = {"--benchmark-record", "--benchmark-advance", "--execute-launch", "--shader-library", "--experimental-realtime", "--headless-audio",
                "--realtime-gameplay", "--realtime-frames", "--realtime-samples",
                "--unicorn", "--experimental-fexcore", "--experimental-fexcore-aot",
                "--experimental-rosetta", "--experimental-arm64-batching",
                "--unset-experimental-arm64-batching", "--experimental-native-blocks"}
    for arg in a.custom_args:
        if arg.split("=", 1)[0] in reserved:
            p.error(f"{arg} is managed by the benchmark, use --backend or --frames for overrides")
    return a


def build_local(build, options):
    split = options.index("--") if "--" in options else len(options)
    src = Path(__file__).resolve().parents[1]
    subprocess.run(["cmake", "-S", src, "-B", build, "-DCMAKE_BUILD_TYPE=Release",
                    "-DPS5_CPU=ON", "-DPS5_SSH_BENCH=ON", *options[:split]], check=True)
    subprocess.run(["cmake", "--build", build, "--target", "ps5_live", *options[split+1:]], check=True)


def client(argv):
    args = parse(argv)
    if args.custom_build_args is not None:
        build_local(args.prepare, args.custom_build_args)
    source = Path(__file__).read_bytes()
    # Keep payload paths local. Only send flags denoting which inputs are present.
    remote_args = dict(vars(args), prepare=bool(args.prepare), image=bool(args.image), shaders=bool(args.shaders))
    remote_args.pop("custom_build_args")
    bootstrap = (f"import sys; source=sys.stdin.buffer.read({len(source)}); "
                 "exec(compile(source,'ssh_bench.py','exec'))")
    ssh = ["ssh", "-o", "BatchMode=yes", "-o", "StrictHostKeyChecking=yes"]
    if args.port:
        ssh += ["-p", str(args.port)]
    ssh += [args.host, shlex.join(["/usr/bin/python3", "-B", "-c", bootstrap,
                                  "--server", json.dumps(remote_args)])]
    with tempfile.TemporaryDirectory() as tmp:
        stage = Path(tmp)
        stage_inputs(args, stage)
        with subprocess.Popen(ssh, stdin=subprocess.PIPE) as proc:
            try:
                with proc.stdin as pipe:
                    pipe.write(source)
                    if any(stage.iterdir()):
                        with tarfile.open(fileobj=pipe, mode="w|gz", compresslevel=1) as archive:
                            for f in stage.rglob("*"):
                                if f.is_file():
                                    archive.add(f, arcname=str(f.relative_to(stage)))
            except BrokenPipeError:
                return proc.wait() or 1
            return proc.wait()


if __name__ == "__main__":
    if sys.argv[1:2] == ["--server"]:
        sys.exit(server(argparse.Namespace(**json.loads(sys.argv[2])), source))
    if sys.argv[1:2] == ["--worker"]:
        worker(int(sys.argv[2]), int(sys.argv[3]))
    else:
        sys.exit(client(sys.argv[1:]))
