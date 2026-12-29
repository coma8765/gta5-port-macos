#!/usr/bin/env python3
"""Report rejected x86-64 instructions using the project's static ARM64 recompiler.

Python 3.10+, Capstone 5, and a matching ps5_native_text build are required.
Run with --help for examples. Only loader-readable input is accepted.
No game code runs. No package extraction, JIT, worker build, or network I/O.
"""
from __future__ import annotations

import argparse
import csv
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import time
from collections import Counter
from concurrent.futures import ProcessPoolExecutor
from contextlib import ExitStack
from dataclasses import dataclass
from functools import partial
from pathlib import Path

ROW = struct.Struct("<II")
TRAPS = {"ud0", "ud1", "ud2", "int", "int3"}
BATCH = 1500
HERE = Path(__file__).resolve().parent


def note(*args):
    print(*args, file=sys.stderr, flush=True)


def require(condition, message):
    if not condition:
        raise ValueError(message)


def setup(root):
    # Use the selected checkout for the decoder, discovery and all lowering.
    sys.dont_write_bytecode = True
    if (HERE / "vendor/capstone").is_dir():
        sys.path.insert(0, str(HERE / "vendor"))
    sys.path.insert(0, str(root / "tools"))
    import arm_native
    import arm_static
    import arm_prebuild
    import capstone
    require(capstone.__version__.split(".")[0] == "5", "Install Capstone 5")
    for mod in (arm_native, arm_static, arm_prebuild):
        require(Path(mod.__file__).resolve().parent == (root / "tools").resolve(),
                f"Unexpected compiler import location for {mod.__name__}")


@dataclass
class Image:
    name: str
    base: int
    entry: int
    image: Path
    seeds: Path
    callbacks: Path
    tables: Path
    digest: str


def operand_kind(insn, op):
    import arm_native as arm
    width = str(op.size * 8)
    if op.type == arm.X86_OP_REG:
        reg = insn.reg_name(op.reg) or ""
        if reg.startswith(("xmm", "ymm", "zmm")):
            return reg[:3]
        if reg in ("ah", "bh", "ch", "dh"):
            return "r8-high"
        if reg.startswith(("st(", "mm")):
            return "fp" + width
        return "r" + width
    if op.type == arm.X86_OP_IMM:
        return "imm" + str((insn.imm_size or op.size) * 8)
    if op.type == arm.X86_OP_MEM:
        return ("m" + width + (" segment" if op.mem.segment else "")
                + (" indexed" if op.mem.index else ""))
    return "other" + width


def rejection(insn):
    """Confirm an inventory omission against the same compiler's lower()."""
    import arm_native as arm
    try:
        arm.lower(insn)
    except arm.Unsupported as error:
        tb, location = error.__traceback__, "unknown"
        while tb:
            code = tb.tb_frame.f_code
            if code.co_name not in ("rejection", "require"):
                location = f"{Path(code.co_filename).name}:{tb.tb_lineno}"
            tb = tb.tb_next
        classes = ", ".join(operand_kind(insn, op) for op in insn.operands)
        return insn.mnemonic, classes, location
    raise ValueError("An inventory omission unexpectedly passed compiler lowering")


def init_worker(root, image):
    global text
    setup(root)
    from native_warm import StartupText
    text = StartupText(str(image.base), image.image)


def examine(batch):
    """Measure membership in the real inventory. Do not emulate its filters."""
    import arm_native as arm
    rows = [{"pc": text.base + off, "hex": text.data[off:off+size].hex(),
             "sources": ("static",)} for off, size, _ in batch]
    blocks, _, _ = arm.inventory(rows, len(rows), image=text, allow_empty=True)
    native = {ins.address: ins for seq in blocks.values() for ins, *_ in seq}
    counts, misses, indirect = Counter(), [], []
    for off, size, scope in batch:
        pc, end = text.base + off, text.base + off + size
        while pc < end:
            ins = native.pop(pc, None)
            if ins is None:
                # The inventory has already decoded these bytes. Only re-read
                # rejected sites to recover operand details and exception lines.
                ins = next(arm.decoder.disasm(text.data[pc-text.base:pc-text.base+min(15, end-pc)],
                                               pc, 1), None)
                require(ins is not None and ins.id, f"Inconsistent decode at {pc:#x}")
                misses.append((pc - text.base, scope, *rejection(ins)))
            else:
                counts[scope, ins.mnemonic] += 1
            if ins.mnemonic in ("call", "jmp", "lcall", "ljmp"):
                if ins.operands and ins.operands[0].type != arm.X86_OP_IMM:
                    indirect.append((pc - text.base, scope, ins.mnemonic, operand_kind(ins, ins.operands[0])))
            pc += ins.size
        require(pc == end, "Instruction crossed a discovery boundary")
    require(not native, "Unexpected instruction addresses from inventory")
    return counts, misses, indirect


def ranges(path):
    """Sorted, non-overlapping RX spans saved by discovery."""
    with path.open("rb") as src:
        while chunk := src.read(ROW.size * 8192):
            yield from ROW.iter_unpack(chunk)


def partition(default, expanded):
    # Report original sites once. Splits can change at new entry points.
    # Walk both sorted span streams and require full inclusion of the first.
    original = ranges(default)
    active = next(original, None)
    if not expanded:
        if active:
            yield (*active, "default")
        for span in original:
            yield (*span, "default")
        return
    for pos, size in ranges(expanded):
        end = pos + size
        while active and active[0] < end:
            begin, length = active
            require(begin >= pos, "Extended discovery omitted default bytes")
            if pos < begin:
                yield (pos, begin-pos, "extra")
            stop = min(end, begin + length)
            yield (begin, stop-begin, "default")
            pos = stop
            active = ((stop, begin+length-stop) if stop < begin + length
                      else next(original, None))
        if pos < end:
            yield (pos, end-pos, "extra")
    require(active is None, "Extended discovery lost a default span")


def batches(default, expanded, gaps, name, size):
    pos, batch = 0, []
    for off, length, scope in partition(default, expanded):
        require(pos <= off < off+length <= size, "Invalid or overlapping discovery spans")
        if pos < off:
            gaps.writerow((name, hex(pos), hex(off), off-pos))
        batch.append((off, length, scope))
        pos = off + length
        if len(batch) == BATCH:
            yield batch
            batch = []
    if pos < size:
        gaps.writerow((name, hex(pos), hex(size), size-pos))
    if batch:
        yield batch


def ordered(pool, chunks, jobs):
    """Bound submitted work and keep output stable regardless of scheduling."""
    from collections import deque
    pending = deque()
    for chunk in chunks:
        pending.append(pool.submit(examine, chunk))
        if len(pending) >= 2 * jobs:
            yield pending.popleft().result()
    for future in pending:
        yield future.result()


def inventory(root, img, folder, baseline, expanded, jobs):
    start = time.monotonic()
    accepted, rejected, branches = Counter(), Counter(), Counter()
    final = expanded or baseline
    workers = min(jobs, max(1, (final["rows"] + BATCH - 1) // BATCH))
    with ExitStack() as stack:
        def writer(name):
            return csv.writer(stack.enter_context((folder / name).open("w", newline="", encoding="utf-8")))
        sites, indirect, gaps = map(writer, ["sites.csv", "indirect.csv", "gaps.csv"])
        chunks = batches(folder / "baseline.rows", folder / "extended.rows" if expanded else None,
                         gaps, img.name, final["image_bytes"])
        pool = stack.enter_context(ProcessPoolExecutor(max_workers=workers, initializer=init_worker,
                                                       initargs=(root, img)))
        progress = 0
        for counts, misses, transfers in ordered(pool, chunks, workers):
            accepted.update(counts)
            for offset, scope, mnemonic, operands, why in misses:
                rejected[scope, mnemonic, operands, why] += 1
                sites.writerow((img.name, hex(offset), scope, mnemonic, operands, why))
            for offset, scope, mnemonic, kind in transfers:
                branches[scope, mnemonic] += 1
                indirect.writerow((img.name, hex(offset), scope, mnemonic, kind))
            previous = progress
            progress += sum(counts.values()) + len(misses)
            if progress // 1_000_000 > previous // 1_000_000:
                note(f"{img.name}  {progress:,}/{final['decoded']:,} instructions checked")
    normal = sum(v for k, v in accepted.items() if k[0] == "default")
    normal += sum(v for k, v in rejected.items() if k[0] == "default")
    require(normal == baseline["decoded"], "Default inventory count does not match discovery")
    require(sum(accepted.values()) + sum(rejected.values()) == final["decoded"],
            "Combined inventory count does not match discovery")
    note(f"{img.name}  {sum(rejected.values()):,} rejected of {final['decoded']:,} sites")
    return {"name": img.name, "sha256": img.digest, "rx_base": hex(img.base),
            "entry_rx_offset": hex(img.entry - img.base), "default": baseline, "extended": expanded,
            "inventory_seconds": round(time.monotonic()-start, 3),
            "accepted": [(*k, v) for k, v in sorted(accepted.items())],
            "rejected": [(*k, v) for k, v in sorted(rejected.items())],
            "indirect": [(*k, v) for k, v in sorted(branches.items())]}


def extract(executable, tool, work, libraries):
    """Give the loader the selected file even without an installed title tree."""
    import arm_prebuild as pre
    tree = work / "input"
    (tree / "sce_sys").mkdir(parents=True)
    (tree / "sce_sys/param.json").write_text('{"entry":"eboot.bin"}\n')
    shutil.copyfile(executable, tree / "eboot.bin")
    expected = pre.digest(tree / "eboot.bin")
    candidates = []
    if libraries:
        # Match the loader's search paths. Never scan unrelated game assets.
        for prefix in ("", "sce_module", "fakelib", "Media/Modules"):
            src = executable.parent / prefix
            if not src.is_dir() or src.resolve() != src:
                continue
            for path in sorted(src.iterdir()):
                if path.suffix not in (".prx", ".sprx") or path.is_symlink() or not path.is_file():
                    continue
                dest = tree / prefix / path.name
                dest.parent.mkdir(exist_ok=True, parents=True)
                shutil.copyfile(path, dest)
                if prefix == "Media/Modules":
                    candidates.append(dest)
    image, seeds = work / "image", work / "seeds"
    callbacks, tables = work / "callbacks", work / "tables"
    args = [tool, tree, image, "--seeds", seeds, "--callbacks", callbacks, "--tables", tables]
    if libraries:
        args.extend(["--libraries", work / "libraries"])
    proc = subprocess.run(args, capture_output=True, text=True, stdin=subprocess.DEVNULL,
                          env={**os.environ, "PS5_SELECTED_EXECUTABLE_SHA256": expected})
    require(proc.returncode == 0, proc.stderr.strip() or f"Loader failed ({proc.returncode})")
    base, entry = map(int, proc.stdout.split())
    images = [Image("eboot.bin", base, entry, image, seeds, callbacks, tables, expected)]
    if libraries:
        by_digest = {}
        for path in candidates:
            by_digest.setdefault(pre.digest(path), []).append(path.relative_to(tree).as_posix())
        for index, lib in enumerate(pre.read_libraries(work / "libraries", base, image.stat().st_size), 1):
            names = by_digest.get(lib.sha256, [])
            name = names[0] if len(names) == 1 else f"library-{index}"
            images.append(Image(name, lib.base, lib.entry, lib.image, lib.seeds,
                                lib.callbacks, lib.tables, lib.sha256))
    return images


def discover(img, destination, extended=False):
    """Use exactly the static generator's loader metadata and both providers."""
    import arm_pointers
    import arm_prebuild
    import arm_static
    import arm_tables
    from native_warm import StartupText
    start = time.monotonic()
    text = StartupText(str(img.base), img.image)
    seeds, meta = arm_prebuild.read_seeds(img.seeds)
    slots = {int(slot): reg for slot, reg in
             (line.split() for line in img.callbacks.read_text().splitlines())}
    readonly = tuple(arm_tables.ranges(img.tables.read_bytes()))
    providers = (arm_pointers.pointers(slots), partial(arm_tables.targets, readonly=readonly))
    stats = {}
    stock = arm_static.MAX_DECODE_ATTEMPTS
    # One attempt at most per RX byte. The optional second pass changes
    # only this in-process budget, never the checkout or production build.
    budget = max(stock, len(text.data)) if extended else stock
    note(f"{img.name}  {'extended' if extended else 'default'} discovery, limit {budget:,}")
    try:
        if extended:
            arm_static.MAX_DECODE_ATTEMPTS = budget
        rows = arm_static.discover(text.data, img.base, img.entry, limit=budget,
                                   seeds=seeds, providers=providers, stats=stats)
    finally:
        arm_static.MAX_DECODE_ATTEMPTS = stock
    rows.sort(key=lambda row: row["pc"])
    end = used = 0
    with destination.open("wb") as out:
        for row in rows:
            off, size = row["pc"] - img.base, len(row["hex"]) // 2
            require(end <= off < off + size <= len(text.data), "Invalid discovery range")
            require(text.data[off:off+size].hex() == row["hex"], "Discovery bytes differ from RX")
            out.write(ROW.pack(off, size))
            end, used = off + size, used + size
    stats.update(image_bytes=len(text.data), discovered_bytes=used, metadata=meta,
                 rows=len(rows), seconds=round(time.monotonic()-start, 3), budget=budget)
    note(f"{img.name}  {stats['decoded']:,} decoded, {stats['invalid']:,} invalid, "
         f"capped={bool(stats['capped'])}")
    return stats


def scan(root, img, folder, extend, jobs):
    folder.mkdir()
    baseline = discover(img, folder / "baseline.rows")
    expanded = None
    if baseline["capped"] and extend and baseline["image_bytes"] > baseline["budget"]:
        expanded = discover(img, folder / "extended.rows", extended=True)
    return inventory(root, img, folder, baseline, expanded, jobs)


def summarize(results, default_only=False):
    import arm_native

    accepted, rejected, forms = Counter(), Counter(), Counter()
    for result in results:
        for scope, name, n in result["accepted"]:
            if not default_only or scope == "default":
                accepted[name] += n
        for scope, name, operands, why, n in result["rejected"]:
            if not default_only or scope == "default":
                rejected[name] += n
                forms[name, operands, why] += n
    decoded = sum(accepted.values()) + sum(rejected.values())
    traps = sum(rejected[m] for m in TRAPS)
    # A selected older checkout may only distinguish CPUID and UD2.
    exits = getattr(arm_native, "CHECKED_EXITS", ("cpuid", "ud2"))
    checked = {m: rejected[m] for m in sorted(exits) if rejected[m]}
    steps = [r["default"] if default_only else r["extended"] or r["default"] for r in results]
    used = sum(step["discovered_bytes"] for step in steps)
    total = sum(step["image_bytes"] for step in steps)
    summary = dict(decoded=decoded, accepted=sum(accepted.values()), rejected=sum(rejected.values()),
                   rejected_forms=len(forms), rejected_mnemonics=len(rejected),
                   rejected_only_mnemonics=len(rejected.keys() - accepted.keys()),
                   mixed_mnemonics=len(rejected.keys() & accepted.keys()),
                   trap_sites={m: rejected[m] for m in sorted(TRAPS) if rejected[m]},
                   checked_exits=checked, unsupported_sites=sum(rejected.values()) - sum(checked.values()),
                   non_trap_rejections=sum(rejected.values()) - traps,
                   invalid_decodes=sum(s["invalid"] for s in steps),
                   indirect_transfers=sum(s["indirect"] for s in steps),
                   discovery_capped=any(s["capped"] for s in steps),
                   rx_bytes=total, discovered_bytes=used, undiscovered_bytes=total - used,
                   rx_coverage_percent=round(100 * used / total, 4))
    return summary, accepted, rejected, forms


def compiler_info(root, tool):
    import capstone
    import arm_prebuild
    import arm_static
    revision = None
    if (root / ".git").exists() and shutil.which("git"):
        git = subprocess.run(["git", "-C", str(root), "rev-parse", "HEAD"],
                             capture_output=True, text=True)
        if git.returncode == 0:
            revision = git.stdout.strip()
    elif (root / "compiler-revision.txt").is_file():
        revision = (root / "compiler-revision.txt").read_text().strip()
    files = sorted(Path(module.__file__) for module in tuple(sys.modules.values())
                   if getattr(module, "__file__", None)
                   and Path(module.__file__).parent == root / "tools")
    return dict(revision=revision, loader_sha256=arm_prebuild.digest(tool),
                capstone=capstone.__version__, default_limit=arm_static.MAX_DECODE_ATTEMPTS,
                source_sha256={f.name: arm_prebuild.digest(f) for f in files})


def write_report(out, items, compiler):
    results = [result for result, _ in items]
    summary, yes, no, forms = summarize(results)
    normal, base_yes, base_no, base_forms = summarize(results, True)
    images = []
    for result in results:
        stats = {k: v for k, v in result.items() if k not in ("accepted", "rejected", "indirect")}
        stats["default_totals"] = summarize([result], True)[0]
        stats["totals"] = summarize([result])[0]
        images.append(stats)
    report = dict(schema_version=1, compiler=compiler, default_totals=normal, totals=summary,
                  images=images,
                  interpretation=[
                      "Sites count decoded instructions once per image. Dynamic frequency is unknown.",
                      "Offsets are relative to the first byte of the loader's executable region.",
                      "Rejected means arm_native.inventory omitted the site and arm_native.lower raised Unsupported.",
                      "Forms group mnemonic, operand classes and the compiler rejection location.",
                      "Extra sites belong to the optional wider discovery pass only.",
                      "Indirect transfers may have multiple targets. Unvisited gaps can contain data or padding.",
                      "An accepted site does not establish runtime correctness or full worker compilation."])
    (out / "summary.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    with (out / "forms.csv").open("w", newline="", encoding="utf-8") as f:
        writer = csv.writer(f)
        writer.writerow(["mnemonic", "operand_classes", "rejection_at", "rejected_sites",
                         "default_rejected", "extra_rejected", "trap"])
        for key in sorted(forms, key=lambda k: (-forms[k], k)):
            writer.writerow([*key, forms[key], base_forms[key], forms[key]-base_forms[key], int(key[0] in TRAPS)])
    with (out / "mnemonics.csv").open("w", newline="", encoding="utf-8") as f:
        writer = csv.writer(f)
        writer.writerow(["mnemonic", "rejected_sites", "accepted_sites", "discovered_sites",
                         "default_rejected", "default_accepted", "extra_rejected", "extra_accepted"])
        for m in sorted(no.keys() | yes.keys(), key=lambda m: (-no[m], -yes[m], m)):
            writer.writerow([m, no[m], yes[m], no[m]+yes[m], base_no[m], base_yes[m],
                             no[m]-base_no[m], yes[m]-base_yes[m]])
    headers = {
        "sites.csv": ["image", "rx_offset_hex", "scope", "mnemonic", "operand_classes", "rejection_at"],
        "indirect.csv": ["image", "rx_offset_hex", "scope", "mnemonic", "operand_class"],
        "gaps.csv": ["image", "rx_start_hex", "rx_end_exclusive_hex", "bytes"],
    }
    for name, header in headers.items():
        with (out / name).open("wb") as dst:
            dst.write((",".join(header)+"\r\n").encode())
            for _, folder in items:
                with (folder / name).open("rb") as src:
                    shutil.copyfileobj(src, dst)
    return summary


def locate_root(arg):
    for root in ([arg] if arg else [HERE, HERE.parent, Path.cwd(), Path.cwd().parent]):
        root = root.expanduser().resolve()
        if (root / "tools/arm_native.py").is_file() and (root / "tools/arm_static.py").is_file():
            return root
    raise ValueError("Provide --repo pointing to the emulator checkout with tools/arm_native.py")


def run(args):
    root = locate_root(args.repo)
    setup(root)
    import arm_prebuild
    path = args.eboot.expanduser().resolve()
    require(path.is_file(), "Input must be a readable eboot.bin file")
    with path.open("rb") as f:
        require(f.read(4) not in (b"\x7fFIH", b"\x7fLIH", b"\x7fCNT"),
                "Package input is unsupported. Supply an already readable eboot.bin")
    tool = (args.extractor or root / "build/ps5_native_text").expanduser().resolve()
    require(tool.is_file() and os.access(tool, os.X_OK),
            "Provide --extractor pointing to the project's built ps5_native_text executable")
    out = (args.out or Path.cwd() / "eboot-report").expanduser().absolute()
    require(not out.exists() and not out.is_symlink(), f"Choose a new --out directory. {out} exists")
    out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".eboot-audit-", dir=out.parent) as tmp:
        work = Path(tmp)
        try:
            images = extract(path, tool, work, args.libraries)
            items = []
            for index, img in enumerate(images):
                folder = work / str(index)
                result = scan(root, img, folder, args.extended, args.jobs)
                items.append((result, folder))
            stage = work / "report"
            stage.mkdir()
            summary = write_report(stage, items, compiler_info(root, tool))
            require(not out.exists() and not out.is_symlink(), "Output path appeared during scan")
            stage.rename(out)
        except arm_prebuild.Failure as exc:
            raise ValueError(f"Loader validation failed ({exc})") from exc
    if summary["discovery_capped"]:
        note("Discovery was capped. Counts cover only the discovered instructions.")
    print(json.dumps({"output": str(out), **summary}, indent=2))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="""Examples
  python3 analyze_eboot.py /path/to/eboot.bin
  python3 analyze_eboot.py /path/to/eboot.bin --extended --libraries --out full-report
  python3 analyze_eboot.py eboot.bin --repo /path/to/emulator --extractor /build/ps5_native_text""")
    parser.add_argument("eboot", type=Path, help="ELF or readable SELF accepted by the emulator loader")
    parser.add_argument("--repo", type=Path, help="trusted emulator checkout, auto-detected by default")
    parser.add_argument("--extractor", type=Path, help="matching executable, default REPO/build/ps5_native_text")
    parser.add_argument("-o", "--out", type=Path, help="new directory, default ./eboot-report")
    parser.add_argument("--libraries", action="store_true",
                        help="include adjacent application PRXs selected by the actual loader")
    parser.add_argument("--extended", action="store_true",
                        help="for capped images, retry with a higher decode budget and label additional sites")
    parser.add_argument("-j", "--jobs", type=int, default=min(4, os.cpu_count() or 1),
                        help="inventory worker processes (1 through 16, default up to 4)")
    args = parser.parse_args()
    if not 1 <= args.jobs <= 16:
        parser.error("--jobs must be between 1 and 16")
    os.umask(0o077)
    try:
        run(args)
    except ModuleNotFoundError as exc:
        parser.error(f"Missing module {exc.name}. Use the matching compiler checkout and Capstone 5")
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as exc:
        parser.exit(1, f"Analysis failed — {exc}\n")


if __name__ == "__main__":
    main()
