"""Summarize private live renderer logs without publishing paths or raw diagnostics."""
import argparse
from collections import Counter
import json
from pathlib import Path
from statistics import median


RUNS = ("cold", "warm", "prepared")
WINDOW_COUNTS = ("frames", "shown", "completed", "dropped", "failed")
DROP_COUNTS = ("dropped_occluded", "dropped_closed", "dropped_backpressure", "dropped_no_drawable")
TIMERS = ("lookup", "restore", "preload_import", "startup_join", "queue", "prepare",
          "handoff", "worker_spawn", "worker_setup", "setup_wait", "worker_request", "worker_handoff",
          "guest_export", "compile", "import", "pipeline", "draw_wait", "frame_wait")
STAGES = ("setup", "lookup", "restore", "queue", "project", "export", "import",
          "publish", "bind", "pipeline", "replay")
REASONS = {
    "invalid_shader_game_path",
    "invalid_scoped_image_input", "unverified_indexed_color_load",
    *(f"{problem}_shader_tool_{name}" for problem in ("missing", "invalid", "untrusted")
      for name in ("root", "worker", "python", "first_draw", "translate_stage", "spirv-val", "spirv-as",
                   "spirv-dis", "metal_bin", "metal", "metallib", "metal-nm", "air-validate")),
    "realtime_shader_compiler_unavailable", "realtime_export_failed", "realtime_export_timeout",
    "realtime_shader_cache_miss", "compiled_metal_pipeline_failed", "compiled_metal_library_failed",
    "shader_queue_full", "cancelled", "projection_count", "shader_draw_count", "scoped_write_failed",
    "realtime_prepared_draw_order", "invalid_window_shader_frame", "export_send_failed",
    "export_spawn_failed", "shader_projection_count_mismatch", "shader_projection_key_mismatch",
    "realtime_shader_file_unavailable", "realtime_shader_file_read_failed", "compiled_artifact_read_failed",
    "compiled_artifact_unavailable", "compiled_draw_capture_mismatch", "compiled_module_hash_mismatch",
    "invalid_compiled_metadata", "ordered_pack_translation_unavailable", "metal_unavailable",
    "unsupported_realtime_shader_index", "invalid_realtime_shader_source", "realtime_shader_index_coverage",
    "shader_store_requires_private_directory", "invalid_window_shader_config", "metal_translation_hash_mismatch",
    "backend_unqualified", "ambiguous_dependency", "scoped_mapping_overlap",
    "deadline", "menu_probe_complete", "unresolved_call", "submission_ready",
    "realtime_export_refused", "realtime_export_exited", "realtime_export_protocol",
    "realtime_export_startup_timeout", "realtime_prewarm_identity_mismatch", "ordered_draw_artifact_unavailable",
    "ordered_frame_artifact_identity_mismatch", "ordered_metal_pack_capture_mismatch",
    "missing_ordered_draw_artifact", "extra_ordered_draw_artifact", "compiled_draw_packet_mismatch",
    "empty_realtime_shader_index", "invalid_realtime_shader_index", "invalid_realtime_shader_index_key",
    "duplicate_realtime_shader_index_key", "realtime_shader_index_entry_limit", "realtime_shader_file_size",
    "realtime_shader_source_draw_count", "realtime_shader_source_not_live", "invalid_realtime_shader_empty_source",
    "invalid_realtime_prewarm_digest", "conflicting_realtime_shader_library", "missing_realtime_shader_library",
    "expected_owned_realtime_shader", "invalid_shader_projection_packet", "missing_linear_sampled_backing",
    "ordered_execution_failed", "shader_batch_size", "shader_queue_closed", "shader_queue_timeout",
    "shader_store_create", "shader_store_read", "shader_store_publish", "shader_store_size",
    "invalid_window_shader_workspace", "window_shader_config_write_failed", "export_poll_failed",
    "export_spawn_actions", "export_spawn_attributes",
    "invalid_realtime_shader_toolchain", "unverified_realtime_shader_artifact", "realtime_shader_input_mismatch",
    "realtime_shader_changed_during_import", "compiled_storage_proof_identity_mismatch",
    "unsupported_compiled_fixed_function_state", "realtime_shader_toolchain_mismatch",
    "ordered_pack_library_hash_mismatch", "compiled_image_metadata_mismatch", "missing_range",
}


def distribution(samples):
    if not samples:
        return None
    values = sorted(samples)
    n = len(values)
    return dict(count=n, median=median(values), p95=values[(95*n-1)//100], maximum=values[-1])


def number(text):
    if not text.isascii() or not text.isdecimal() or len(text) > 20:
        raise ValueError("invalid counter")
    value = int(text)
    if value >= 1 << 64:
        raise ValueError("counter overflow")
    return value


def fields(tokens):
    row = {}
    for token in tokens:
        name, _, value = token.partition("=")
        if not name or not value or name in row:
            raise ValueError("missing or duplicate field")
        row[name] = value if name in ("stage", "reason") else number(value)
        if name in ("blocked", "projected", "ok", "reused") and row[name] > 1:
            raise ValueError("invalid flag")
    return row


def lines(path):
    with path.open(encoding="utf-8", errors="replace") as stream:
        # A killed worker can leave a plausible but incomplete final counter.
        for line in stream:
            if line.endswith("\n") or line == "RT_SHADER_END":
                yield line


def worker_timings(root, sequence, projected, times):
    # Only open logs for export attempts observed in this launch.
    path = (root / "projected" if projected else root) / str(sequence) / "shader-export.log"
    if not path.is_file():
        return
    for line in lines(path):
        if line.startswith("RT_EXPORT_HANDOFF "):
            times["worker_handoff"].append(fields(line.split()[1:])["elapsed_us"])
        elif line.startswith("RT_SHADER_TIMING "):
            row = fields(line.split()[1:])
            for key in ("guest_export", "compile"):
                if key + "_us" in row:
                    times[key].append(row[key + "_us"])


def summary(log, requests=None):
    times = {name: [] for name in TIMERS}
    lookups, jobs, exports, failures = Counter(), Counter(), Counter(), Counter()
    frames, fallbacks, full_imports = {}, set(), set()
    translations = Counter()
    seen, attempted, failed_attempts = set(), set(), set()
    first_failure = stats = session_stop = None
    cancelled_publication = indexed_flips = None
    cancelled_graphics = False
    first_presented = window = None
    ended = False
    blocked = 0
    for line in log:
        if line.startswith("INDEXED_TRANSLATIONS "):
            row = fields(line.split()[1:])
            if row.keys() != {"hits", "misses"}:
                raise ValueError("invalid indexed translation counters")
            translations.update(row)
            translations["jobs"] += 1
            continue
        # The drawable callback and final window report are independent of
        # renderer shutdown. Only the explicit callback confirms first display.
        if line in ("WINDOW first_presented=1", "WINDOW first_presented=1\n"):
            if first_presented:
                raise ValueError("duplicate first presentation")
            first_presented = True
            continue
        if line.startswith("WINDOW fps="):
            if window is not None:
                raise ValueError("duplicate window statistics")
            window = fields(t for t in line.split() if t.partition("=")[0] in WINDOW_COUNTS + DROP_COUNTS)
            if not all(k in window for k in WINDOW_COUNTS) or window["shown"] > window["completed"]:
                raise ValueError("invalid window statistics")
            # Reports with drop causes are emitted after all commands drain.
            has_causes = any(k in window for k in DROP_COUNTS)
            outcomes = window["completed"] + window["failed"] + window["dropped"]
            if outcomes > window["frames"] or (has_causes and outcomes < window["frames"]):
                raise ValueError("inconsistent window frame count")
            if has_causes and (not all(k in window for k in DROP_COUNTS) or
                               sum(window[k] for k in DROP_COUNTS) != window["dropped"]):
                raise ValueError("inconsistent dropped frames")
            continue
        # Automatic prints one terminal session object, even on a stop before
        # renderer creation. Its frames field is unrelated to Metal draws.
        if line.startswith("{") and '"graphics_submission"' in line:
            try:
                session = json.loads(line)
            except ValueError:
                continue
            if isinstance(session.get("executed"), bool) and isinstance(session.get("reason"), str):
                if session_stop is not None:
                    raise ValueError("duplicate Automatic session")
                reason = session["reason"]
                session_stop = reason if reason in REASONS else "redacted"
                cancelled_graphics = (session["executed"] and reason == "cancelled" and
                                      session.get("graphics_submission") == "graphics" and
                                      session.get("source_unchanged", True) is True)
                if "indexed_flips" in session:
                    if type(session["indexed_flips"]) is not int:
                        raise ValueError("invalid indexed flip count")
                    indexed_flips = number(str(session["indexed_flips"]))
                    if indexed_flips and not session["executed"]:
                        raise ValueError("indexed flips without guest execution")
            continue
        if line.startswith("RT_EXPORT_STARTUP "):
            row = fields(line.split()[1:])
            times["worker_setup"].append(row["setup_us"])
            times["worker_spawn"].append(row["spawn_us"])
            continue
        # A cancelled publication must be the final work in this session.
        if line.startswith(("RT_EXPORT_WORKER ", "RT_SHADER_REQUEST ", "RT_SHADER_READY ",
                            "RT_SHADER_RESTORE ", "RT_SHADER_RANGES ")):
            cancelled_publication = None
        if line.startswith("RT_EXPORT_WORKER "):
            row = fields(line.split()[1:])
            if row.get("ok") == 0:
                failed_attempts.add((row.get("sequence"), row.get("projected")))
            if not row["reused"] and "spawn_us" in row:
                times["worker_spawn"].append(row["spawn_us"])
            if "setup_wait_us" in row:
                times["setup_wait"].append(row["setup_wait_us"])
            times["worker_request"].append(row["request_us"])
            continue
        if line.startswith("RT_SHADER_WARMUP "):
            row = fields(line.split()[1:])
            if row["packs"]:
                times["preload_import"].append(row["import_us"])
            continue
        if line.startswith("RT_SHADER_STARTUP "):
            times["startup_join"].append(fields(line.split()[1:])["join_us"])
            continue
        if not line.startswith(("RT_SHADER_", "RT_PROJECT_FALLBACK ")):
            continue
        tag, *parts = line.split()
        event = tag.removeprefix("RT_SHADER_")
        if event not in ("LOOKUP", "QUEUE", "EXPORT", "IMPORT", "PIPELINE", "FAILURE",
                         "FRAME", "WAIT", "PREP", "STATS", "END", "RT_PROJECT_FALLBACK"):
            continue
        if ended:
            raise ValueError("expected a single renderer session")
        if event == "END":
            if parts:
                raise ValueError("invalid end marker")
            ended = True
            continue
        if event == "STATS":
            if stats is not None:
                raise ValueError("duplicate queue statistics")
            stats = fields(parts)
            continue
        seq = number(parts[0])
        cancelled_publication = None
        attempted.add(seq)
        if event == "RT_PROJECT_FALLBACK":
            # The remainder is an arbitrary private exception message.
            fallbacks.add(seq)
            continue
        row = fields(parts[1:])
        if event not in ("WAIT", "PIPELINE", "FAILURE"):
            key = (event, seq, row["projected"] if event in ("EXPORT", "IMPORT") else None)
            if key in seen:
                raise ValueError("duplicate shader record")
            seen.add(key)
        if event == "LOOKUP":
            for name in ("prepared", "memory", "restored", "missing"):
                lookups[name] += row[name]
            times["lookup"].append(row["lookup_us"])
            if "restore_us" in row:
                times["restore"].append(row["restore_us"])
        elif event == "QUEUE":
            jobs["new"] += row["new"]
            jobs["joined"] += row["joined"]
            times["queue"].append(row["us"])
        elif event in ("EXPORT", "IMPORT", "PIPELINE"):
            times["handoff" if event == "EXPORT" else event.lower()].append(row["us"])
            failures[event] += 1 - row["ok"]
            if not row["ok"]:
                failed_attempts.add((seq, row.get("projected")))
            if event == "EXPORT":
                exports["projected" if row["projected"] else "full"] += 1
                if requests is not None:
                    worker_timings(requests, seq, row["projected"], times)
            elif event == "IMPORT" and not row["projected"] and row["ok"]:
                full_imports.add(seq)
        elif event == "FAILURE" and first_failure is None:
            stage, reason = row["stage"], row["reason"]
            if (row == {"stage": "publish", "reason": "cancelled"} and
                    ("LOOKUP", seq, None) in seen and session_stop is None and stats is None):
                cancelled_publication = seq
            first_failure = dict(sequence=seq, draw=row.get("draw"),
                                 stage=stage if stage in STAGES else "other",
                                 reason=reason if reason in REASONS else "redacted")
        elif event == "FRAME":
            frames[seq] = row["draws"]
            if not row["blocked"] and row["wait_us"]:
                raise ValueError("wait on an unblocked frame")
            blocked += row["blocked"]
            times["frame_wait"].append(row["wait_us"])
        elif event == "WAIT":
            times["draw_wait"].append(row["us"])
        elif event == "PREP":
            times["prepare"].append(row["us"])

    # The marker can arrive after the window samples shown but before it prints the snapshot.
    if first_presented and window is not None and not window["completed"]:
        raise ValueError("presentation without a completed command")

    # Final queue counters also include requests cancelled before the worker began.
    if stats is not None:
        if (jobs["new"] > stats["unique"] or jobs["joined"] > stats["dedup"] or
                stats["completed"] + stats["failed"] != stats["unique"]):
            raise ValueError("inconsistent queue statistics")
        jobs = dict(new=stats["unique"], joined=stats["dedup"],
                    completed=stats["completed"], failed=stats["failed"])
    elif jobs:
        jobs = dict(jobs, completed=None, failed=None)

    n = len(frames)
    first_draw = next((seq for seq, count in frames.items() if count), None)
    recovered = sum(bool(frames.get(seq)) for seq in fallbacks & full_imports)
    unfinished = attempted - frames.keys()
    # Close can interrupt the final commit after lookup. Keep those lookup
    # attempts, but never count a frame that didn't reach RT_SHADER_FRAME.
    if (cancelled_publication is not None and cancelled_graphics and ended and first_draw is not None and
            stats and stats.get("frames") == n + 1 and not stats["failed"] and
            unfinished == {cancelled_publication} and recovered == len(fallbacks) and
            all(projected and seq in fallbacks for seq, projected in failed_attempts)):
        first_failure = None
        unfinished.clear()
    else:
        cancelled_publication = None
    if first_failure:
        status = "failed"
    elif not ended and not (session_stop and not attempted):
        status = "truncated"
    elif first_draw is None and not indexed_flips:
        status = "stopped_before_draw"
    elif unfinished or recovered != len(fallbacks):
        status = "truncated"
    elif first_draw is None:
        status = "indexed_only"
    else:
        status = "observed"
    presentation = None
    if first_presented or window:
        presentation = window or dict.fromkeys(WINDOW_COUNTS)
        presentation["first_presented"] = first_presented
        presentation["submitted"] = presentation.pop("frames")
    return dict(status=status, ended=ended, session_stop=session_stop,
                before_first_draw=first_draw is None and not indexed_flips,
                presentation=presentation, indexed_flips=indexed_flips, cancelled_publication=cancelled_publication,
                indexed_translations=translations or None,
                first_draw_sequence=first_draw, first_failure=first_failure,
                frames=n, completed_draws=sum(frames.values()) if n else None,
                wait_free_frames=n-blocked if n else None, wait_free_pct=100*(n-blocked)/n if n else None,
                blocked_pct=100*blocked/n if n else None,
                lookups=lookups or None, jobs=jobs or None,
                exports=dict(projected=exports["projected"], full=exports["full"]),
                export_failures=failures["EXPORT"], import_failures=failures["IMPORT"],
                pipeline_failures=failures["PIPELINE"], fallbacks=len(fallbacks), recovered=recovered,
                timings_us={name: distribution(samples) for name, samples in times.items()})


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    for run in RUNS:
        parser.add_argument("--" + run, type=Path, metavar="LOG")
        parser.add_argument("--" + run + "-requests", type=Path, metavar="DIR")
    args = vars(parser.parse_args(argv))
    result = {}
    for run in RUNS:
        path, requests = args[run], args[run + "_requests"]
        if requests is not None and (not path or not requests.is_dir()):
            parser.error(f"expected --{run} and a matching request directory")
        if path:
            try:
                result[run] = summary(lines(path), requests)
            except (OSError, ValueError, KeyError, IndexError):
                parser.error(f"unreadable or invalid {run} evidence")
    if not result:
        parser.error("supply at least one renderer log")
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
