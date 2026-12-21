"""Audit live Metal readbacks and input receipts. A pixel change does not prove motion."""

from hashlib import sha256
import json
from pathlib import Path
import re
import runpy
import zlib


def require(condition, message):
    if not condition:
        raise ValueError(message)


def check_light(pixels):
    # Centre of the starting flower in the 3840x2160 readback. Ignore alpha.
    # The missing mask made the entire area black. Leave ample room for CRT noise.
    lit = sum(max(pixels[i:i + 3]) >= 48 for y in range(1400, 1544)
              for i in range((y * 3840 + 1824) * 4, (y * 3840 + 2016) * 4, 4))
    require(lit >= 192 * 144 // 10, "starting flower obscured by lighting mask")
    return lit


def readback(path):
    size = 3840 * 2160 * 4
    if (path / "pixels.z").exists():
        require((path / "pixels.z").stat().st_size <= size + 65536, f"oversized pixels at {path.name}")
        decoder = zlib.decompressobj()
        pixels = decoder.decompress((path / "pixels.z").read_bytes(), size + 1)
        require(decoder.eof and not decoder.unused_data, f"invalid compressed pixels at {path.name}")
        expected = (path / "hash").read_text()
    else:
        pixels = (path / "selected-flip.rgba").read_bytes()
        expected = json.loads((path / "flip-lifecycle.json").read_bytes())["rgba_sha256"]
    require(len(pixels) == size and sha256(pixels).hexdigest() == expected,
            f"readback mismatch at {path.name}")
    return expected, pixels


HOLDS = {"right": "PAD_RIGHT", "jump-right": "PAD_RIGHT", "left": "PAD_LEFT",
         "hold-cross": "PAD_CROSS", "wiggle": "PAD_WIGGLE"}


def wire_action(action):
    # Circle uses the existing manual pad protocol until the next decision.
    return "pad-2000" if action == "circle" else action


def telemetry(run, actions):
    rows, decisions, holds = [], set(), []
    previous = 0
    active = None
    with (run / "live.log").open() as log:
        for line in log:
            seq = len(rows) + 1
            if line.startswith("RT_DECISION "):
                require(line.strip() == f"RT_DECISION {seq}" and seq > 963 and seq not in decisions
                        and active is None, f"unexpected decision at {seq}")
                decisions.add(seq)
            elif line.startswith(("PAD_RIGHT ", "PAD_LEFT ", "PAD_CROSS ", "PAD_WIGGLE ")):
                expected_marker = HOLDS.get(actions.get(seq))
                require(line.strip() == f"{expected_marker} {seq}" and seq in decisions
                        and active is None, f"unexpected hold at {seq}")
                active = seq
            elif line.startswith("PAD_RELEASE "):
                marker = re.fullmatch(r"PAD_RELEASE (\d+) samples=(\d+)", line.strip())
                require(marker and active is not None and int(marker[1]) == seq == active + 24
                        and int(marker[2]) > 0, f"invalid pad release at {seq}")
                holds.append(dict(press=active, release=seq, samples=int(marker[2])))
                active = None
            elif line.startswith("RT_FRAME "):
                row = json.loads(line[9:])
                require(row["origin"] == "live" and row["backend"] == "metal"
                        and row["status"] == "gpu_completed" and row["clock"] == "monotonic"
                        and row["output_reused"] is False and row["gpu_us"] > 0
                        and row["queue"] == 1 and row["sequence"] == row["ticket"] == seq
                        and row["slot"] == (seq - 1) % 2 and row["display_ticket"] == (seq + 1) // 2
                        and row["render_wait_ticket"] == seq // 2
                        and previous <= row["resume_ns"] <= row["submit_ns"] <= row["gpu_commit_ns"]
                        < row["gpu_complete_ns"] <= row["retire_ns"] <= row["guest_ret_ns"],
                        f"unverified frame {seq}")
                previous = row["guest_ret_ns"]
                rows.append(row)
    expected = sorted(n for n, action in actions.items() if action in HOLDS)
    require(active is None and [h["press"] for h in holds] == expected
            and all(h["release"] <= len(rows) for h in holds), "incomplete pad hold")
    return rows, decisions, holds


def audit(run: Path, frames: int, actions: dict[int, str]) -> dict:
    """Check a completed gameplay run. Actions are keyed by decision sequence."""
    try:
        bench = runpy.run_path(str(Path(__file__).resolve().parents[3] / "tools/ssh_bench.py"))
        guest = json.loads((run / "guest.json").read_bytes())
        require(frames >= 963 and guest["track"] == "live" and guest["executed"] is True
                and guest["source_unchanged"] is True and guest["reason"] == "live_frame_limit"
                and guest["submissions_returned"] == guest["frame_budget_renewals"] == frames,
                "incomplete live execution")
        rows, decisions, holds = telemetry(run, actions)
        require(len(rows) == frames and actions.keys() <= decisions and all(n <= frames for n in decisions),
                "missing frames or requested decisions")
        samples = {seq: bench["digest"](run / "samples" / f"{seq}.rgba")
                   for seq in bench["CHECKPOINTS"]}
        bench["check_samples"](samples)

        root = run / "observations"
        saved = sorted(int(p.name) for p in root.iterdir() if p.name.isdecimal() and p.is_dir())
        require(963 in saved and saved[0] > 0 and saved[-1] <= frames, "invalid observation range")
        require(all(rows[n - 1]["nonblack_pixels"] > 0 for n in saved), "unexpected black observation")
        require({int(p.parent.name) for p in root.glob("[0-9]*/step-control")} == decisions | {963},
                "decision and control files disagree")
        for seq in decisions | {963}:
            path = root / str(seq)
            receipt = (path / "registration.json").read_bytes()
            registration = json.loads(receipt)
            row = rows[seq - 1]
            require(registration["status"] == "matched" and registration["sequence"] == seq
                    and registration["queue"] == row["queue"] and registration["slot"] == row["slot"]
                    and registration["flip_packet_word_offset"] == row["flip_offset"]
                    and row["nonblack_pixels"] > 0, f"invalid receipt at {seq}")
            action = "cross" if seq == 963 else actions.get(seq, "advance")
            control = (path / "step-control").read_bytes()
            if seq == frames and seq not in actions and control.startswith(b"stop\n"):
                action = "stop"
            require(action in HOLDS or action in ("advance", "cross", "circle") or
                    (action == "stop" and seq == frames), f"invalid action at {seq}")
            require(control == f"{wire_action(action)}\n{sha256(receipt).hexdigest()}\n".encode(),
                    f"control mismatch at {seq}")
            if action in ("cross", "jump-right"):
                for marker in ("cross-pressed", "cross-released"):
                    require((path / marker).read_bytes() == b"1\n", f"missing {marker} at {seq}")

        # Only changed, nonblack frames have observations, including during a hold.
        checks = {963, *actions}
        for seq in sorted(checks):
            after = next((n for n in saved if n > seq), None)
            if after is not None:
                checks.add(after)
        for hold in holds:
            checks.update(n for n in saved if hold["press"] < n <= hold["release"])
            after = next((n for n in saved if n >= hold["release"]), None)
            if after is not None:
                checks.add(after)
        checks.add(saved[-1])
        lighting = None
        check_start = frames >= 1899 and not any(seq < 1899 for seq in actions)
        if check_start:
            checks.add(1899)
        hashes = {}
        for seq in sorted(checks):
            hashes[str(seq)], pixels = readback(root / str(seq))
            if check_start and seq == 1899:
                lighting = dict(sequence=seq, lit_pixels=check_light(pixels))
        menu_pixels = 4233724 if samples[963] == bench["M1_MENU"] else 4245138
        require(hashes["963"] == samples[963] and rows[962]["nonblack_pixels"] == menu_pixels,
                "wrong menu readback")
        return dict(frames=frames, reason=guest["reason"], source_unchanged=True,
                    checkpoints=samples, decisions=len(decisions), holds=holds,
                    readbacks=hashes, lighting=lighting,
                    performance=bench["window"](rows, 2, frames, 1000 / 60))
    except (OSError, KeyError, IndexError, TypeError, AttributeError, zlib.error, ArithmeticError) as exc:
        raise ValueError(f"invalid gameplay evidence: {exc}") from exc
