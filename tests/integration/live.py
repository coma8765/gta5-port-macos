"""Private tests prepare a session but never dispatch an instruction."""
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile


DEFERRED = {
    "--prepare": 403,
    "--prepare-atexit": 402,
    "--prepare-dt-init": 398,
    "--prepare-main": 398,
    "--prepare-game-intent": 397,
    "--prepare-video-out": 396,
    "--prepare-user-service": 395,
    "--prepare-pad-init": 394,
    "--prepare-initial-user": 393,
    "--prepare-pad-open": 392,
    "--prepare-pad-info": 391,
    "--prepare-copy": 390,
    "--prepare-sysmodule": 389,
    "--prepare-ngs2-query": 388,
    "--prepare-allocate": 388,
    "--prepare-ngs2-create": 387,
    "--prepare-sampler": 385,
    "--prepare-submixer": 385,
    "--prepare-voices": 382,
    "--prepare-reverb": 382,
    "--prepare-voice-run": 381,
    "--prepare-mastering": 381,
    "--prepare-routing": 381,
    "--prepare-outputs": 381,
    "--prepare-threads": 377,
    "--prepare-records": 376,
    "--prepare-save-user": 376,
    "--prepare-dialogs": 373,
    "--prepare-missing": 369,
    "--prepare-universal": 368,
    "--prepare-registration": 365,
    "--prepare-graphics": 364,
    "--prepare-agc": 363,
    "--prepare-defaults": 360,
    "--prepare-driver": 359,
    "--prepare-direct": 356,
    "--prepare-buffers": 356,
    "--prepare-owner": 355,
    "--prepare-name-limit": 354,
    "--prepare-sync-buffer": 354,
    "--prepare-sync-registration": 354,
    "--prepare-surface-layout": 354,
    "--prepare-surface-allocate": 354,
    "--prepare-surface-map": 354,
    "--prepare-display-buffers": 354,
    "--prepare-display-attributes": 353,
    "--prepare-register-buffers": 352,
    "--prepare-stream-label": 352,
    "--prepare-stream-map": 352,
    "--prepare-stream-views": 352,
    "--prepare-static-data": 352,
    "--prepare-resource-entry": 352,
    "--prepare-sections": 351,
    "--prepare-shader-input": 351,
    "--prepare-create-shader": 350,
    "--prepare-shader-inputs": 350,
    "--prepare-graphics-callbacks": 350,
    "--prepare-callback-table": 350,
    "--prepare-frequency": 349,
    "--prepare-resource-fill": 348,
    "--prepare-resource-lookups": 348,
    "--prepare-resource-allocation": 348,
    "--prepare-bulk-copy": 348,
    "--prepare-resource-tables": 348,
    "--prepare-callback-allocation": 348,
    "--prepare-application-storage": 348,
    "--prepare-operator-new": 347,
    "--prepare-thread-pad": 346,
    "--prepare-worker-start": 345,
    "--prepare-worker-release": 344,
    "--prepare-worker-parent": 343,
    "--prepare-worker-group": 343,
    "--prepare-resource-reader": 343,
    "--prepare-reader-free": 343,
    "--prepare-image-header": 343,
    "--prepare-image-data": 342,
    "--prepare-image-workspace": 342,
    "--prepare-image-inflate": 342,
    "--prepare-image-pixels": 342,
    "--prepare-image-release": 342,
    "--prepare-texture-layout": 342,
    "--prepare-texture-map": 342,
    "--prepare-texture-upload": 342,
    # Launch binds the submission adapter, remainderf and eight float math imports.
    "--prepare-launch": 287 - 1 - 1 - 8,
}


def prepare(path, valid, mode="--prepare", before=None):
    if before is None:
        before = hashlib.sha256(path.read_bytes()).digest()
    proc = subprocess.run([sys.argv[1], path, mode], stdout=subprocess.PIPE, timeout=15)
    report = json.loads(proc.stdout)
    if (proc.returncode != (0 if valid else 1) or report["executed"] is not False or
            report["graphics_submission"] != "not_reached" or "graphics_source" in report or
            report["capture_file"] != "none" or report["dispatch_count"] or report["atexit_returns"] or report["callbacks_returned"] or
            report["texture_source_released"] is not False or report["continued_libc_calls"] != 0 or
            report["verified"] is not False or report["game_intent_returned"] or
            report["video_buffers_registered"] or report["agc_initialized"] or report["uds_registered"] or report["thread_status"] is not None or report["save_data_initialized"] or
            report["save_dialog_initialized"] or report["common_initialized"] or report["save_dialog_loaded"] or
            report["pad_initialized"] or report["provider"] or
            report["source_unchanged"] is not True or hashlib.sha256(path.read_bytes()).digest() != before or
            any(report[k] is not None for k in ("guest_pc", "resume_pc", "return_pc", "target", "video_out_handle", "user_service_priority",
                                                "initial_user", "pad_handle", "slot"))):
        raise ValueError("invalid preparation report")
    if valid:
        expected = dict(last_stage="ready", reason="prepared", relative=2812, eager=5,
                        plt=406, deferred=DEFERRED[mode], module="eboot.bin")
        if any(report[k] != v for k, v in expected.items()):
            raise ValueError(f"unexpected startup plan for {mode}")
    elif report["reason"] != "unsupported_source":
        raise ValueError("source gate failed")


if len(sys.argv) == 3:
    # Every mode must leave the same original image intact.
    image = Path(sys.argv[2])
    original = hashlib.sha256(image.read_bytes()).digest()
    for mode in DEFERRED:
        prepare(image, True, mode, original)
else:
    with tempfile.TemporaryDirectory() as scratch:
        path = Path(scratch) / "other.ffpfsc"
        path.write_bytes(b"unrecognized")
        prepare(path, False)
        prepare(path, False, "--prepare-atexit")
        prepare(path, False, "--prepare-launch")
        for source in (path, scratch):
            probe = subprocess.run([sys.argv[1], source, "--auto", "--unknown"],
                                   stderr=subprocess.PIPE, timeout=5)
            if probe.returncode != 2 or b"usage: ps5_live IMAGE --execute-scoped" not in probe.stderr:
                raise ValueError("unrecognized source bypassed shared runtime")
        missing = subprocess.run([sys.argv[1], path.with_suffix(".missing")],
                                 stderr=subprocess.PIPE, timeout=5)
        if missing.returncode != 1 or b"invalid_source" not in missing.stderr:
            raise ValueError("path-only launch did not check the source")
        usage = subprocess.run([sys.argv[1]], stderr=subprocess.PIPE, timeout=5)
        if usage.returncode != 2:
            raise ValueError("missing source accepted")
        if b"--no-worker-optimizations" not in usage.stderr:
            raise ValueError("worker optimization switch missing from usage")
        for selector in ("--experimental-fexcore", "--experimental-fexcore-aot"):
            if selector.encode() + b" |" not in usage.stderr:
                raise ValueError("FEXCore selector missing from usage")
            # Generated builds reject AOT before parsing the frame limit.
            # Checked JIT must still reach the invalid limit when available.
            probe = subprocess.run([sys.argv[1], path, "--execute-launch", selector,
                                    "--experimental-realtime", scratch, "--experimental-frame-lag=0",
                                    "--realtime-frames", "0"], stderr=subprocess.PIPE, timeout=5)
            expected = {b"reason=fexcore_unavailable", b"reason=invalid_realtime_frame_limit"}
            if selector == "--experimental-fexcore-aot":
                expected.add(b"reason=arm_runtime_requires_native")
            if probe.returncode != 2 or expected.isdisjoint(probe.stderr.splitlines()):
                raise ValueError("FEXCore selector was not handled before execution")
        # Trigger the post-parse gameplay check without starting the GPU or guest.
        for flags in (["--trace-menu", scratch], ["--no-worker-optimizations", "--experimental-frame-lag=0"],
                      ["--experimental-frame-lag=1", "--no-worker-optimizations"]):
            parsed = subprocess.run([sys.argv[1], path, "--execute-launch", *flags, "--compact-readbacks"],
                                    stderr=subprocess.PIPE, timeout=5)
            if parsed.returncode != 2 or b"reason=invalid_realtime_gameplay_configuration" not in parsed.stderr:
                raise ValueError("worker optimization switch rejected with frame lag")
        for args in (["--prepare-launch", "--unset-experimental-arm64-batching"],
                     ["--prepare-launch", "--experimental-native-blocks"],
                     ["--execute-launch", "--experimental-native-blocks", "--experimental-rosetta"],
                     ["--execute-launch", "--unset-experimental-arm64-batching", "--experimental-arm64-batching"],
                     ["--prepare-launch", "--experimental-arm64-batching"],
                     ["--execute-launch", "--experimental-arm64-batching", "--experimental-rosetta"],
                     ["--execute-launch", "--experimental-rosetta", "--experimental-arm64-batching"],
                     ["--execute-launch", "--experimental-arm64-batching", "--experimental-arm64-batching"],
                     ["--prepare-launch", "--experimental-rosetta"],
                     ["--execute-launch", "--experimental-rosetta", "--experimental-rosetta"]):
            if subprocess.run([sys.argv[1], path, *args], timeout=5).returncode != 2:
                raise ValueError("invalid CPU option accepted")
        capture = path.with_suffix(".ps5s")
        if subprocess.run([sys.argv[1], path, "--prepare", "--capture-submission", capture],
                          timeout=5).returncode != 2 or capture.exists():
            raise ValueError("capture allowed during preparation")
        for mode in ("--prepare-launch", "--execute-launch"):
            if subprocess.run([sys.argv[1], path, mode, "--runtime-stdin"],
                              stdin=subprocess.DEVNULL, timeout=5).returncode != 2:
                raise ValueError("runtime channel accepted without a valid mapping")
        for mode, flags in (
            ("--execute-launch", ["--experimental-realtime", scratch, "--compact-readbacks"]),
            ("--execute-launch", ["--experimental-realtime", scratch, "--realtime-gameplay", scratch]),
            ("--execute-launch", ["--experimental-rosetta", "--experimental-realtime"]),
            ("--prepare-launch", ["--experimental-realtime", scratch]),
            ("--prepare-launch", ["--legacy-gpu-support"]),
            ("--execute-launch", ["--legacy-gpu-support", "--experimental-realtime", scratch]),
            ("--execute-launch", ["--experimental-realtime", scratch, "--legacy-gpu-support"]),
            ("--execute-launch", ["--legacy-gpu-support", "--realtime-frames", "5"]),
            ("--execute-launch", ["--legacy-gpu-support", "--legacy-gpu-support"]),
            ("--execute-launch", ["--shader-library"]),
            ("--execute-launch", ["--shader-requests"]),
            ("--execute-launch", ["--shader-requests", ""]),
            ("--execute-launch", ["--shader-requests", "--sync-gpu"]),
            ("--execute-launch", ["--shader-requests", scratch, "--shader-requests", scratch]),
            ("--prepare-launch", ["--shader-requests", scratch]),
            ("--execute-launch", ["--benchmark-advance"]),
            ("--execute-launch", ["--no-shader-prep", "--experimental-shader-prep"]),
            ("--execute-launch", ["--no-shader-prep", "--no-shader-prep"]),
            ("--execute-launch", ["--no-shader-prep", "--shader-store", scratch]),
            ("--execute-launch", ["--experimental-shader-prep", "--no-worker-optimizations"]),
            ("--execute-launch", ["--benchmark-record"]),
            ("--execute-launch", ["--sync-gpu", "--sync-gpu"]),
            ("--execute-launch", ["--trace-menu"]),
            ("--execute-launch", ["--trace-menu", scratch, "--trace-menu", scratch]),
            ("--execute-launch", ["--benchmark-neutral"]),
            ("--execute-launch", ["--trace-menu", scratch, "--benchmark-neutral"]),
            ("--execute-launch", ["--no-worker-optimizations", "--no-worker-optimizations"]),
            ("--execute-launch", ["--experimental-realtime", scratch, "--experimental-frame-lag=2"]),
            ("--execute-launch", ["--experimental-realtime", scratch, "--experimental-frame-lag="]),
            ("--execute-launch", ["--experimental-realtime", scratch, "--experimental-frame-lag=0", "--experimental-frame-lag=1"]),
            ("--execute-launch", ["--experimental-realtime", scratch, "--sync-gpu", "--experimental-frame-lag=1"]),
            ("--execute-launch", ["--experimental-realtime", scratch, "--cross-frame", "--cross-frame"]),
            ("--execute-launch", ["--experimental-realtime", scratch, "--sync-gpu", "--cross-frame"]),
            ("--execute-launch", ["--experimental-realtime", scratch, "--cross-frame", "--sync-gpu"]),
            ("--execute-launch", ["--realtime-frames", "0"]),
            ("--execute-launch", ["--experimental-realtime"]),
            ("--execute-launch", ["--experimental-realtime", scratch, "--realtime-frames", "0"]),
            ("--execute-launch", ["--experimental-realtime", scratch, "--realtime-frames", "4x"]),
            ("--execute-launch", ["--experimental-realtime", scratch, "--continue-submissions", scratch]),
        ):
            if subprocess.run([sys.argv[1], path, mode, *flags], timeout=5).returncode != 2:
                raise ValueError("invalid real-time invocation accepted")
