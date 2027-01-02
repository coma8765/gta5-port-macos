"""Bind reduced draw results only to registered allocations in the input snapshot."""
import hashlib
from pathlib import Path
import re
import subprocess


def contexts(data, resources, rows, args, shader_type, parse_probe, first):
    indices = {pos: i for i, (_, _, pos) in enumerate(resources)}
    stages = ["-"] * len(resources)
    pixels = {}
    for row in rows:
        stage, _, _, _, _, pos = row
        if stage not in ("pixel", "primitive"):
            continue
        index = indices[pos]
        if stages[index] != "-":
            raise ValueError("Ambiguous draw program registration")
        stages[index] = "p" if stage == "pixel" else "v"
        if stage == "pixel":
            pixels[index] = row
    if not pixels:
        raise ValueError("No registered pixel allocation")
    try:
        result = subprocess.run([args.probe.resolve(), "--no-metal", "--pixel-draws", "".join(stages)],
                                input=data, capture_output=True, timeout=args.timeout)
    except subprocess.TimeoutExpired as exc:
        raise ValueError("Pixel draw analysis timed out") from exc
    if result.returncode:
        raise ValueError(result.stderr.decode(errors="replace").strip() or "Pixel draw analysis failed")
    output = result.stdout.decode("ascii")
    missing = re.findall(r"^UNMATCHED\t(\d+)$", output, re.M)
    output = re.sub(r"^UNMATCHED\t\d+\n", "", output, flags=re.M)
    batch = []
    last = -1
    for name, resource, offset in re.findall(r"^END\t(pixel-(\d+)-(\d+))$", output, re.M):
        if int(resource) not in pixels or not last < int(offset) < 65536:
            raise ValueError("Invalid pixel draw association")
        last = int(offset)
        _, _, code, _, header, pos = pixels[int(resource)]
        shader = shader_type(f"pixel-{first+len(batch):06}", "pixel", hashlib.sha256(code).hexdigest(),
                             len(code), Path(name), refs=1)
        batch.append((shader, header, pos, last))
    if not batch and not missing:
        raise ValueError("Missing pixel draw results")
    parse_probe(output, [s for s, *_ in batch])
    return batch, ("unmatched pixel program at draw word " + missing[0] if missing else "")


def golden_draw(probe, data, word, wave, primitive, pixel, entries, *, metal):
    """Run one immutable, generated PS5S draw. Only a missing device returns None."""
    if not data or wave not in (32, 64) or not 0 <= word < 65536:
        raise ValueError("context: absent or invalid draw")
    if any(not re.fullmatch("[0-9a-f]{64}", key) for key in (primitive, pixel)):
        raise ValueError("context: invalid stage digest")
    if len(entries) != 2 or any(not 0 < entry < 1 << 48 or entry % 256 for entry in entries):
        raise ValueError("context: invalid entry pair")
    command = [probe, "--metal" if metal else "--no-metal", "--golden-draw",
               str(word), str(wave), primitive, pixel, *map(str, entries)]
    result = subprocess.run(command, input=data, capture_output=True, timeout=30)
    if result.returncode:
        raise ValueError(result.stderr.decode(errors="replace").strip() or "draw probe failed")
    if not metal and result.stdout == b"verified\n":
        return True
    if metal and result.stdout == b"unavailable\n":
        return None
    if metal and re.fullmatch(b"[0-9a-f]{32}\n", result.stdout):
        return bytes.fromhex(result.stdout.decode())
    raise ValueError("invalid draw probe result")
