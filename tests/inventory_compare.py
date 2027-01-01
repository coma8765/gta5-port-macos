"""Static checks only. Generate native imports without invoking a guest."""
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

tests = Path(__file__).resolve().parent
sys.path.insert(0, str(tests / "loader"))
from plan import assemble, library

sys.path.insert(0, str(tests.parent / "tools"))
from inventory_compare import summarize

sys.path.insert(0, str(tests / "runtime"))
from native_libraries import DATA, RX, callback_image, library as native_library

probe, llvm, *extractor = sys.argv[1:]
tool = tests.parent / "tools" / "inventory_compare.py"


def compare(source, code=0):
    run = subprocess.run([sys.executable, "-B", tool, "--probe", probe, source],
                         stdout=subprocess.PIPE, timeout=15)
    assert run.returncode == code, run
    doc = json.loads(run.stdout)
    assert doc["executed"] is False
    assert all(doc[key] == "unknown" for key in ("gpu_completion", "presentation", "interaction"))
    return doc


with tempfile.TemporaryDirectory() as scratch:
    root = Path(scratch)
    source = root / "app"
    (source / "sce_sys").mkdir(parents=True)

    def startup(stage=None, reason=None, code=0, *, mappings=False):
        mode = "--mappings" if mappings else "--startup"
        run = subprocess.run([probe, mode, source], capture_output=True, timeout=15)
        assert run.returncode == code and not run.stderr, run
        assert len(run.stdout) < (32768 if mappings else 1024) and str(source).encode() not in run.stdout
        assert b"eboot.bin" not in run.stdout and b"guest.prx" not in run.stdout
        result = json.loads(run.stdout)
        assert ("mappings" in result) == mappings
        assert result["executed"] is result["prepared"] is False and result["profile"] == "scoped"
        assert result["admission"] == ("blocked" if stage else "no_static_blocker"), result
        assert (result.get("stage"), result.get("reason")) == (stage, reason), result
        return result

    def risks(code=0):
        proc = subprocess.run([probe, "--dynamic-risks", source], capture_output=True, timeout=15)
        assert proc.returncode == code and not proc.stderr
        assert str(source).encode() not in proc.stdout and b"eboot.bin" not in proc.stdout
        doc = json.loads(proc.stdout)
        assert doc["executed"] is doc["prepared"] is False
        assert (doc["mappings"] is None) == (doc["dynamic_risks"] is None)
        return doc["dynamic_risks"]

    failed = compare(source, 1)
    for name in ("bare", "launch"):
        assert failed[name]["status"] == "fail" and failed[name]["counts"] is None
    (source / "sce_sys/param.json").write_text("{}")
    entry = source / "eboot.bin"
    startup("entry", "missing_entry", 1)
    assert startup("entry", "missing_entry", 1, mappings=True)["mappings"] is None
    assert risks(1) is None
    entry.write_bytes(b"invalid")
    startup("entry", "unsupported_wrapper", 1)
    blocked = compare(source)
    for name in ("bare", "launch"):
        assert blocked[name]["status"] == "blocked" and blocked[name]["counts"] is None

    # The live profile currently requires an exact dependency set.
    names = ["libSceNgs2", "libSceAgcDriver", "libSceAgc", "libSceUserService",
             "libSceNpUniversalDataSystem", "libSceAudioOut", "libSceSysmodule",
             "libSceSystemService", "libSceVideoOut", "libSceNpGameIntent", "libScePad",
             "libSceCommonDialog", "libSceRtc", "libSceSaveData.native",
             "libSceSaveDataDialog.native", "libkernel", "libc"]
    deps = []
    for i, name in enumerate(names):
        module = {"libSceSaveData.native": "libSceSaveData_native",
                  "libSceSaveDataDialog.native": "libSceSaveDataDialog"}.get(name, name)
        deps.extend([name + ".prx", module, name if name == "libSceSaveDataDialog.native" else f"spare{i}"])
    for dep in deps:
        library(root, llvm, dep, ".text\nret")

    def generate(count, *, eager_object=False, local_tls=False):
        first = (".data\n.type FirstImportXXXX,@object\n.quad FirstImportXXXX\n.text"
                 if eager_object else "call FirstImportXXXX@PLT")
        if local_tls:
            first = '.section .tbss,"awT",@nobits\nlocal: .zero 8\n.text\nlea local@TLSGD(%rip), %rdi'
        assemble(root, llvm, "app/eboot.bin", f"""
            .text
            .global _start
            _start:
                {first}
                call ExitHandlerXXXX@PLT
                ret
        """, "-shared" if local_tls else "-pie", "-e", "_start", "-Ttext=0x2000", "-z", "lazy",
                 "--unresolved-symbols=ignore-all", "--no-as-needed", *deps[:3 * count])
        data = bytearray(entry.read_bytes())
        struct.pack_into("<H", data, 7, 0x209)
        struct.pack_into("<H", data, 16, 0xfe10)
        # Repurpose two DT_NEEDED entries per dependency as module/library tags.
        phoff, = struct.unpack_from("<Q", data, 32)
        size, num = struct.unpack_from("<HH", data, 54)
        dynamic, = (struct.unpack_from("<Q", data, h + 8)[0]
                    for h in range(phoff, phoff + size * num, size)
                    if struct.unpack_from("<I", data, h)[0] == 2)
        for i in range(count):
            base = dynamic + i * 48
            module, = struct.unpack_from("<Q", data, base + 24)
            lib, = struct.unpack_from("<Q", data, base + 40)
            if names[i] != "libSceSaveDataDialog.native":
                lib = module
            struct.pack_into("<QQQQ", data, base + 16,
                             0x61000045, i << 48 | 0x101 << 32 | module,
                             0x61000049, i << 48 | 1 << 32 | lib)
        data = data.replace(b"FirstImportXXXX", b"rEh728kXk3w#A#A")
        data = data.replace(b"ExitHandlerXXXX", b"XXXXXXXXXXX#A#A")
        entry.write_bytes(data)
        return data

    def diagnostic(image):
        entry.write_bytes(image)
        report = json.loads(subprocess.check_output([probe, "--compare", source]))
        assert report["entry_relocations"] == {"rela": {}, "plt": {"7": 2}}
        return report["native_imports"]

    # Reuse the generated session libc. The fixture writes ELF files only.
    fixture = root / "fixture"
    subprocess.run(["/usr/bin/clang++", "-std=c++20", tests / "runtime/scoped_validation_fixture.cpp",
                    "-o", fixture], check=True)
    generated = root / "generated"
    subprocess.run([fixture, generated, "1"], check=True)
    libc = source / "sce_module/libc.prx"
    libc.parent.mkdir()
    valid = (generated / "sce_module/libc.prx").read_bytes()
    lazy = (generated / "eboot.bin").read_bytes()
    entry.write_bytes(lazy)
    # Even a lazy-only image requires libc for session admission. Static
    # counts remain available to callers when preparation would be blocked.
    missing = startup("native_objects", "missing_native_libc")
    assert missing["deferred_slots"] == 1 and missing["unresolved_eager_objects"] == 0
    assert startup("native_objects", "missing_native_libc", mappings=True)["mappings"] is None
    libc.write_bytes(b"invalid")
    startup("native_objects", "unsupported_wrapper")
    libc.write_bytes(valid.replace(b"#D#A", b"#D#B"))
    startup("native_objects", "invalid_native_object_export")
    libc.write_bytes(valid)
    control = startup()
    assert control["deferred_slots"] == 1 and control["startup_issues"] == 0

    # A previously valid selection can disappear before the next inspection.
    offline = source.rename(root / "offline")
    startup("entry", "source_io", 1)
    assert startup("entry", "source_io", 1, mappings=True)["mappings"] is None
    assert risks(1) is None
    offline.rename(source)
    assert startup() == control

    def with_segments(raw, segments, bias, tls=None):
        # Move the program header table past the fixture so any appended
        # zero-fill PT_LOADs leave the file-backed segments intact.
        struct.pack_into("<Q", raw, 32, len(raw))
        raw.extend(raw[64:64 + 3 * 56])
        struct.pack_into("<H", raw, 56, 3 + len(segments) + bool(tls))
        for address, size, flags in segments:
            raw.extend(struct.pack("<IIQQQQQQ", 1, flags, 0, address - bias, 0, 0, size, 1))
        if tls:
            # Back the first eight template bytes with the writable LOAD.
            offset, address = struct.unpack_from("<QQ", raw, 64 + 56 + 8)
            size, align = tls
            raw.extend(struct.pack("<IIQQQQQQ", 7, 4, offset, address, 0, 8, size, align))
        return raw

    def added_segments(*segments, agc=False):
        raw = callback_image("libSceAgc", "libSceAgc", ("2JtWUUiYBXs",)) if agc else callback_image()
        entry.write_bytes(with_segments(raw, segments, 0x800000))

    primary, secondary, page = 0x50000000, 0x5a000000, 4096
    # Touching the primary heap is legal. Only the expanded secondary heap
    # overlaps the one-byte segment at the end of the default reservation.
    added_segments((primary - page, page, 6), (primary, 0, 6),
                   (secondary + 16 * 1024**2, 1, 6))
    layout = startup(mappings=True)["mappings"]
    assert layout["module_count"] == 1 and layout["segment_count"] == 4
    assert layout["default"] == dict(secondary_heap_bytes=16 * 1024**2, conflicts=[],
                                     conflict_count=0, truncated=False)
    wide = layout["extended_mappings"]
    assert wide["secondary_heap_bytes"] == 64 * 1024**2 and wide["conflict_count"] == 1
    assert wide["conflicts"] == [dict(left={"reservation": "secondary_heap"},
                                      right={"module": 0, "segment": 4}, overlap_bytes=page)]

    risk = risks()
    assert risk["runtime_observed"] is False and risk["secondary_default"]["image_overlap_bytes"] == 0
    assert risk["secondary_extended"] == dict(capacity_bytes=64 * 1024**2, image_overlap_bytes=page,
                                               largest_gap_bytes=48 * 1024**2 - page)
    entry.write_bytes(callback_image(names=("gQX+4GDQjpM", "tIhsqj0qsFE")))
    assert risks()["imports"] == dict(heap=2, virtual=0, direct=0, map=0, deferred=2)
    entry.write_bytes(callback_image("libkernel", "libkernel", ("L-Q3LEjIbgA", "7oxv3PPCumo")))
    assert risks()["imports"] == dict(heap=0, virtual=1, direct=0, map=1, deferred=2)

    # Preserve a writable tail immediately followed by a no-access segment.
    # The containing heap intersects both but the two segments do not overlap.
    added_segments((primary, 12, 6), (primary + 12, page - 12, 0))
    layout = startup("mappings", "scoped_mapping_overlap", mappings=True)["mappings"]
    hits = layout["default"]["conflicts"]
    assert len(hits) == 2 and [h["overlap_bytes"] for h in hits] == [12, page - 12]
    assert all({"reservation": "primary_heap"} in (h["left"], h["right"]) for h in hits)

    # The TLS control page is always reserved. Graphics defaults depend
    # on whether the corresponding runtime service was selected.
    fs = 0x60000000
    bank, spacing, extent = 0x51000000, 2 << 20, 12 * 0x4000
    banks = ("defaults_public", "defaults_internal", "agc_public", "agc_internal")
    span = (len(banks) - 1) * spacing + extent
    for agc in (False, True):
        added_segments((bank, span, 6), (fs, page, 6), agc=agc)
        layout = startup("mappings", "scoped_mapping_overlap", mappings=True)["mappings"]
        expected = dict.fromkeys(banks, extent) if agc else {}
        expected["main_tls"] = page
        for profile in ("default", "extended_mappings"):
            hits = layout[profile]["conflicts"]
            assert len(hits) == len(expected)
            assert {s["reservation"]: h["overlap_bytes"] for h in hits
                    for s in (h["left"], h["right"]) if "reservation" in s} == expected, hits

    added_segments(*[(primary + i * page, page, 6) for i in range(65)])
    layout = startup("mappings", "scoped_mapping_overlap", mappings=True)["mappings"]
    for profile in ("default", "extended_mappings"):
        assert layout[profile]["conflict_count"] == 65
        assert layout[profile]["truncated"] and len(layout[profile]["conflicts"]) == 64

    assert risks()["primary_heap"]["image_overlap_bytes"] == 65 * page

    # At the old fixed bias these three LOADs cover the entire primary
    # heap and split the secondary heap between BSS and a no-access tail.
    heap_loads = ((primary, 16 << 20, 6), (secondary, 10_704_112, 6),
                  (secondary + 10_704_112, 28_728_696, 0))
    added_segments(*heap_loads)
    fixed = startup("mappings", "scoped_mapping_overlap", mappings=True)["mappings"]
    for profile, tail in (("default", 6_073_104), ("extended_mappings", 28_728_696)):
        assert [hit["overlap_bytes"] for hit in fixed[profile]["conflicts"]] == [16 << 20, 10_704_112, tail]

    # LLD emits a symbol-free DTPMOD64 for a local general-dynamic TLS access.
    tls_image = generate(1, local_tls=True)
    tls = json.loads(subprocess.check_output([probe, "--compare", source]))["bare"]
    assert summarize(tls)["counts"]["tls_module"] == 1
    slot, = (b for b in tls["bindings"] if b["type"] == 16)
    assert slot["value"] == 1 and not slot["deferred"]
    assert slot["selected"] is slot["required"] is None
    assert startup("typed_plan", "native_tls_resolver_unverified")["rejected_slots"] == 0
    assert startup("typed_plan", "native_tls_resolver_unverified",
                   mappings=True)["mappings"]["module_count"] == 1
    struct.pack_into("<H", tls_image, 16, 3)
    entry.write_bytes(tls_image)
    assert compare(source)["bare"]["counts"]["rejected"] == 1
    wrong_abi = bytearray(lazy)
    struct.pack_into("<H", wrong_abi, 7, 0x309)
    entry.write_bytes(wrong_abi)
    startup("typed_plan", "abi_mismatch")
    entry.write_bytes(generate(1, eager_object=True).replace(b"rEh728kXk3w", b"ZZZZZZZZZZZ"))
    gap = startup("typed_plan", "unresolved_symbol")
    assert gap["unresolved_eager_objects"] == gap["unresolved"] == gap["deferred_slots"] == 1
    assert "ZZZZZZZZZZZ" not in str(gap) and "eboot.bin" not in str(gap)
    libc.unlink()

    # Both importers use symbol index 1, in distinct import namespaces.
    # Missing libc blocks startup but must not hide the complete binding plan.
    guest = source / "Media/Modules/guest.prx"
    guest.parent.mkdir(parents=True)
    main = callback_image("guest", "guest")
    struct.pack_into("<QQ", main, 64 + 112 + 32, 208, 208)
    struct.pack_into("<QQ", main, 768 + 11 * 16, 24, 0)  # DT_BIND_NOW
    entry.write_bytes(main)
    child = native_library(init=False)
    struct.pack_into("<QQ", child, 768 + 13 * 16, 24, 0)
    guest.write_bytes(child)
    mapped = startup("native_objects", "missing_native_libc")
    assert mapped["eager"] == mapped["eager_slots"] == mapped["functions"] == 2, mapped
    assert mapped["unqualified_dependencies"] == mapped["startup_issues"] == mapped["unresolved"] == 0

    def clean_layout(modules, segments):
        layout = startup(mappings=True)["mappings"]
        assert layout["module_count"] == modules and layout["segment_count"] == segments
        for profile, size in (("default", 16), ("extended_mappings", 64)):
            assert layout[profile] == dict(secondary_heap_bytes=size << 20, conflicts=[],
                                           conflict_count=0, truncated=False)
        return layout

    libc.write_bytes(valid)
    assert startup()["rejected_slots"] == 0
    layout = clean_layout(2, 4)
    names_report = subprocess.run([probe, "--mappings", source], check=True, capture_output=True,
                                  env=dict(os.environ, PS5_IMPORT_REPORT="modules"), timeout=15)
    assert names_report.stderr.splitlines() == [b"MODULE 0 eboot.bin", b"MODULE 1 Media/Modules/guest.prx"]
    assert b"guest.prx" not in names_report.stdout and json.loads(names_report.stdout)["mappings"] == layout

    # Reuse the public defaults NID for an ordinary guest export. The name
    # alone must not activate the service.
    init, public, internal = "23LRUSvYu1M", "2JtWUUiYBXs", "wRbq6ZjNop4"
    large = native_library(dependency="inner", request=public)
    # Shift the file-backed LOADs past the leading BSS. Update e_entry,
    # program headers, pointer tags, the export and the import slot together.
    addresses = [24, 64 + 16, 64 + 56 + 16, 64 + 112 + 16, 768 + 512 + 48 + 8, 768 + 792]
    for offset in range(768, 768 + 240, 16):
        if struct.unpack_from("<Q", large, offset)[0] in (4, 5, 6, 12, 23):
            addresses.append(offset + 8)
    for offset in addresses:
        address, = struct.unpack_from("<Q", large, offset)
        struct.pack_into("<Q", large, offset, address + (16 << 20))

    def check_libraries(loads, service=None, *, dependency="libSceAgc", eager=False,
                        bundled=False, tls=(None, None)):
        inner = (libc if bundled else guest).with_name("inner.prx")
        guest.write_bytes(with_segments(large.copy(), loads, primary, tls[0]))
        request = dict(dependency=dependency, request=service, eager=eager) if service else {}
        image = native_library(module="inner", export=public, **request)
        inner.write_bytes(with_segments(image, (), 0, tls[1]))
        layout = clean_layout(3, 6 + len(loads))
        # Both libraries export a function at RX + 1 and initialize at RX + 3.
        # Compare static addresses with the actual scoped providers, in import order.
        report = subprocess.run([probe, "--mappings", source], check=True, capture_output=True,
                                env=dict(os.environ, PS5_IMPORT_REPORT="providers"), timeout=15)
        assert json.loads(report.stdout)["mappings"] == layout
        providers = [int(line.split()[-1]) for line in report.stderr.splitlines()]
        bias = providers[0] - 1 - RX - (16 << 20)
        assert (providers[1] >= 1 << 32) == bundled
        if extractor:
            dest = Path(tempfile.mkdtemp(dir=root))
            libs = dest / "libraries"
            subprocess.run([*extractor, source, dest / "main", "--libraries", libs], capture_output=True,
                           check=True, timeout=15)
            images = json.loads((libs / "manifest.json").read_text())["libraries"]
            assert len(images) == (1 if bundled else 2)
            assert providers[:len(images)] == [lib["base"] + 1 for lib in images]
            assert all(lib["entry"] == lib["base"] + 3 and lib["base"] - RX >= bias for lib in images)
            if not service:
                assert (libs / "2.callbacks").read_text() == f"{images[1]['base'] - RX + DATA + 1016} qsort\n"
        inner.unlink()
        return bias

    check_libraries(heap_loads)
    # Only the second library requests AGC. Its init service leaves all four
    # banks available to the first library, while either defaults call moves it.
    covering = [(primary, span, 6)]
    assert check_libraries(covering, init) == bank
    assert check_libraries(covering, public, eager=True) == bank + span
    assert check_libraries(covering, internal) == bank + span
    # A selected support library can activate the banks without becoming
    # part of the static application manifest.
    assert check_libraries(covering, internal, bundled=True) == bank + span
    # End exactly at the second bank. With defaults active the segment
    # fills the gap after the first bank's final guard.
    assert check_libraries([(primary, spacing, 6)], init) == bank
    assert check_libraries([(primary, spacing - extent, 6)], public) == bank + extent

    # When the second PRX requests locale tables, the first PRX must clear
    # both the locale page and the adjacent errno page.
    locale = [(0x61002000, page, 6)]
    assert check_libraries(locale) == primary
    assert check_libraries(locale, "sUP1hBaouOw", dependency="libc", eager=True) == primary + 2 * page

    # A sparse LOAD in the first PRX may end at FS with no TLS payload.
    # The control page itself is reserved even in that case.
    assert check_libraries([(fs - page, page, 6)]) == primary
    assert check_libraries([(fs, page, 6)]) == primary + page
    # The two templates total one page before alignment. Packing the first
    # 17 bytes into 32 forces the second template onto another page.
    templates = ((17, 16), (page - 17, 256))
    adjacent = [(fs - 2 * page, page, 6)]
    assert check_libraries(adjacent, tls=(templates[0], None)) == primary
    assert check_libraries(adjacent, tls=templates) == primary + 3 * page
    assert check_libraries([(fs - 3 * page, page, 6)], tls=templates) == primary
    # Moving past the graphics banks would put a second LOAD on the lowest
    # TLS page when the bundled provider contributes its own template.
    after_banks = bank + span
    combined = covering + [(primary + fs - after_banks - 2 * page, page, 6)]
    assert check_libraries(combined, public, bundled=True, tls=templates) == after_banks + 3 * page

    # A write-only LOAD cannot supply the initial TLS bytes.
    invalid = native_library()
    struct.pack_into("<I", invalid, 64 + 56 + 4, 2)
    guest.write_bytes(with_segments(invalid, (), 0, templates[0]))
    assert startup("typed_plan", "invalid_scoped_tls_template", 1, mappings=True)["mappings"] is None
    if extractor:
        rejected = subprocess.run([*extractor, source, root / "invalid", "--libraries", root / "libs"],
                                  capture_output=True, timeout=15)
        assert rejected.returncode == 1 and b"invalid_scoped_tls_template" in rejected.stderr
        assert not (root / "invalid").exists() and not (root / "libs").exists()

    # Even the lowest possible bias leaves this LOAD outside the application arena.
    guest.write_bytes(with_segments(native_library(), [(1 << 32, page, 6)], primary))
    assert startup("typed_plan", "native_placement_exhausted", mappings=True)["mappings"] is None
    libc.unlink()
    # Change just the imported libc symbol, not the similarly named guest export.
    guest.write_bytes(child.replace(b"AEJdIVZTEmo#D#C", b"hEQ2Yi4PJXA#D#C"))
    terminal = startup("native_objects", "missing_native_libc")
    assert terminal["terminal"] == terminal["functions"] == 1, terminal
    guest.write_bytes(child.replace(b"AEJdIVZTEmo#D#C", b"XXXXXXXXXXX#D#C"))
    missing = startup("native_objects", "missing_native_libc")
    assert missing["eager"] == 2 and missing["functions"] == missing["eager_slots"] == 1
    assert missing["unresolved"] == missing["rejected_slots"] == missing["startup_issues"] == 1
    libc.write_bytes(valid)
    assert startup("typed_plan", "unresolved_symbol")["unresolved"] == 1
    guest.write_bytes(child.replace(b"libc", b"rare"))
    dependency = startup("typed_plan", "missing_dependency")
    assert dependency["unqualified_dependencies"] == 1, dependency
    assert startup("typed_plan", "missing_dependency", mappings=True)["mappings"] is None
    guest.unlink()
    libc.unlink()

    pair = generate(2)
    phoff, = struct.unpack_from("<Q", pair, 32)
    size, num = struct.unpack_from("<HH", pair, 54)
    headers = [struct.unpack_from("<IIQQQQQQ", pair, h) for h in range(phoff, phoff + size * num, size)]
    (dyn, dyn_size), = ((h[2], h[5]) for h in headers if h[0] == 2)
    tags = dict(struct.iter_unpack("<QQ", pair[dyn:dyn + dyn_size]))

    def address_offset(addr):
        offset, = (h[2] + addr - h[3] for h in headers if h[0] == 1 and h[3] <= addr < h[3] + h[5])
        return offset

    def patch(image, offset, fmt, *values):
        copy = bytearray(image)
        struct.pack_into("<" + fmt, copy, offset, *values)
        return copy

    unavailable = {"reason": "native_imports_unavailable"}
    assert diagnostic(patch(pair, dyn + 78, "H", 0)) == unavailable  # duplicate module
    startup("entry", "invalid_native_tags", 1)
    assert diagnostic(patch(pair, dyn + 94, "H", 0)) == unavailable  # duplicate library
    assert diagnostic(patch(pair, dyn + 16, "Q", 0x60000001)) == unavailable  # missing module
    assert diagnostic(patch(pair, dyn + 46, "H", 64)) == unavailable
    assert diagnostic(pair.replace(b"#A#A", b"#C#A")) == unavailable
    assert diagnostic(pair.replace(b"#A#A", b"#A#C")) == unavailable
    assert diagnostic(pair.replace(b"#A#A", b"#A!A")) == unavailable

    # One module, two independent library tags. The matching library is last.
    multi = patch(pair, dyn + 48, "Q", 0x60000001)
    struct.pack_into("<Q", multi, dyn + 64, 0x60000002)
    multi[dyn + 32:dyn + 48], multi[dyn + 80:dyn + 96] = multi[dyn + 80:dyn + 96], multi[dyn + 32:dyn + 48]
    expected = dict(referenced=2, dependencies=1, libraries=2, exact=1, missing=1, incompatible=0, ambiguous=0,
                    eager=0, eager_unmatched=0)
    # DT_BIND_NOW makes even PLT-only references eager.
    assert diagnostic(patch(multi, dyn + 48, "Q", 24)) == dict(expected, eager=2, eager_unmatched=1)
    for mod, lib, suffix in [(26, 52, b"#0#a"), (62, 63, b"#-#+")]:
        scoped = patch(multi, dyn + 30, "H", mod)
        struct.pack_into("<H", scoped, dyn + 94, lib)
        scoped = scoped.replace(b"rEh728kXk3w#A#A", b"rEh728kXk3w" + suffix)
        scoped = scoped.replace(b"XXXXXXXXXXX#A#A", b"XXXXXXXXXXX#B#" + suffix[-1:])
        assert diagnostic(scoped) == expected
    incompatible = dict(expected, exact=0, incompatible=1)
    assert diagnostic(patch(multi, 7, "H", 0x309)) == incompatible
    assert diagnostic(patch(multi, dyn + 92, "H", 2)) == incompatible
    assert diagnostic(multi.replace(b"#A#A", b"#B#A")) == incompatible

    # Repeat the same symbol index in both slots. The unused symbol is ignored.
    slot = address_offset(tags[23])
    assert diagnostic(patch(multi, slot + 12, "I", 65536)) == unavailable
    assert diagnostic(patch(multi, slot + 12, "I", 0)) == unavailable
    symbols = address_offset(tags[6])
    objects = patch(multi, symbols + 24 + 4, "B", 0x11)
    assert diagnostic(patch(objects, symbols + 48 + 4, "B", 0x11)) == incompatible
    repeated = multi.copy()
    repeated[slot + 36:slot + 40] = repeated[slot + 12:slot + 16]
    assert diagnostic(repeated)["referenced"] == 1

    generate(1)
    single = compare(source)
    partial = single["launch"]
    assert single["catalog"]["blockers"] == ["backend_unqualified"], single
    assert single["catalog"]["counts"]["rejected"] == 0
    assert partial["reason"] == "unknown_native_dependency" and partial["counts"]["rejected"] == 2
    # Trailing padding crosses the per-read boundary without changing the ELF.
    with entry.open("r+b") as stream:
        stream.truncate((64 << 20) + 1)
    assert compare(source)["launch"] == partial
    with entry.open("r+b") as stream:
        stream.truncate((256 << 20) + 1)
    assert compare(source)["launch"]["reason"] == "eboot.bin:module_read_limit"
    data = generate(len(names))
    doc = compare(source)
    assert doc["bare"]["counts"]["bound"] == 0 and doc["bare"]["counts"]["deferred"] == 2, doc
    assert "missing_dependency" in doc["bare"]["reason"], doc
    assert doc["launch"]["counts"]["bound"] == doc["launch"]["counts"]["deferred"] == 1, doc
    assert doc["launch"]["blockers"] == ["backend_unqualified"], doc
    assert doc["launch"]["status"] == "blocked"
    assert doc["catalog"] == doc["launch"]
    # A candidate larger than the remaining aggregate budget cannot be
    # treated as absent when qualifying a stateless replacement.
    candidate = source / "libSceNgs2.prx"
    with candidate.open("xb") as stream:
        stream.truncate(256 << 20)
    exhausted = compare(source)
    for key in ("launch", "catalog"):
        assert exhausted[key]["reason"] == "module_read_limit", exhausted
    candidate.unlink()
    pinned = json.loads(subprocess.check_output([probe, source]))
    assert pinned["track"] == "check" and len(pinned["deferred_calls"]) == 2
    assert entry.read_bytes() == data

    # Compact reports share diagnostics. Count slots, including repeated decisions.
    pinned["diagnostics"] = [{"decision": "deferred"}]
    assert "compact_relative_count" not in pinned["modules"][0]
    assert summarize(pinned)["compact_relative_count"] == 0
    for binding in pinned["bindings"]:
        del binding["decision"]
        binding["diagnostic"] = 0
    assert summarize(pinned)["counts"]["deferred"] == 2
    pinned["bindings"].pop()
    assert summarize(pinned)["counts"] is None

    assert doc["entry_relocations"] == {"rela": {}, "plt": {"7": 2}, "total": 2}

    # A file-backed read-only table area and a separate writable BSS for slots.
    ordinary, slots = 708204, 1636
    base, writable = 0x400000, 0x4000000
    start = 4096
    jump = start + ordinary * 24
    end = jump + slots * 24
    image = bytearray(end)
    struct.pack_into("<16sHHIQQQIHHHHHH", image, 0, b"\x7fELF\x02\x01\x01", 0xfe10, 62, 1,
                     base + 512, 64, 0, 0, 64, 56, 3, 0, 0, 0)
    image[512] = 0xc3
    struct.pack_into("<H", image, 7, 0x209)
    # The catalog can bind this one native dependency without the full profile.
    strings = b"\0rEh728kXk3w#A#A\0libSceNgs2.prx\0libSceNgs2\0"
    image[640:640 + len(strings)] = strings
    module = strings.index(b"libSceNgs2\0")
    struct.pack_into("<IBBHQQ", image, 704 + 24, 1, 0x12, 0, 0, 0, 0)
    struct.pack_into("<5I", image, 768, 1, 2, 1, 0, 0)
    tags = [(7, base + start), (8, ordinary * 24), (9, 24),
            (23, base + jump), (2, slots * 24), (20, 7),
            (5, base + 640), (10, len(strings)), (6, base + 704), (11, 24), (4, base + 768),
            (1, strings.index(b"libSceNgs2.prx")), (0x61000045, 0x101 << 32 | module),
            (0x61000049, 1 << 32 | module), (0, 0)]
    dynamic = 256
    for i, pair in enumerate(tags):
        struct.pack_into("<QQ", image, dynamic + 16 * i, *pair)
    for i, (kind, flags, offset, addr, size, memory) in enumerate([
            (1, 5, 0, base, end, end),
            (1, 6, 0, writable, 0, (ordinary + slots) * 8),
            (2, 4, dynamic, base + dynamic, len(tags) * 16, len(tags) * 16)]):
        struct.pack_into("<IIQQQQQQ", image, 64 + i * 56, kind, flags, offset, addr, addr,
                         size, memory, 8)
    for i in range(ordinary + slots):
        info = 8 if i < ordinary else (1 << 32) | 7
        struct.pack_into("<QQq", image, start + i * 24, writable + 8 * i, info, 0)
    entry.write_bytes(image)
    large = compare(source)
    assert large["entry_relocations"] == {"rela": {"8": ordinary}, "plt": {"7": slots},
                                          "total": ordinary + slots}, large
    for mode in ("bare", "launch", "catalog"):
        summary = large[mode]
        assert summary["status"] == "blocked" and "backend_unqualified" in summary["blockers"]
        assert summary["compact_relative_count"] == ordinary, summary["reason"]
        assert summary["counts"]["relative"] == 0 and sum(summary["counts"].values()) == slots
    assert large["bare"]["counts"]["deferred"] == slots
    assert large["catalog"]["blockers"] == ["backend_unqualified"]
    assert large["catalog"]["counts"]["bound"] == slots
    assert large["launch"]["counts"]["rejected"] == slots
    raw = json.loads(subprocess.check_output([probe, "--compare", source]))["catalog"]
    main = raw["modules"][0]
    assert main["relocation_counts"] == {"8": ordinary, "7": slots}
    assert main["compact_relative_count"] == ordinary
    assert len(raw["bindings"]) == slots and raw["startup_writes"] == list(range(slots))
    assert not raw["deferred_calls"]
    main["compact_relative_count"] -= 1
    assert summarize(raw)["counts"] is None
    main["compact_relative_count"] += 1
    raw["bindings"][0]["type"] = 8
    assert summarize(raw)["counts"] is None

    # One symbol referenced by both tables still counts once.
    native = patch(image, start + 8, "Q", 1 << 32 | 6)
    entry.write_bytes(native)
    assert compare(source)["native_imports"] == dict(referenced=1, dependencies=1, libraries=1,
                                                     exact=1, missing=0, incompatible=0, ambiguous=0,
                                                     eager=1, eager_unmatched=0)
    ready = startup("native_objects", "missing_native_libc")
    assert ready["eager"] == ready["eager_slots"] == ready["functions"] == 1
    assert ready["unresolved"] == ready["rejected_slots"] == ready["startup_issues"] == 0
    entry.write_bytes(native.replace(b"rEh728kXk3w", b"XXXXXXXXXXX"))
    unresolved = compare(source)["native_imports"]
    assert unresolved["eager"] == unresolved["eager_unmatched"] == 1
    gap = startup("native_objects", "missing_native_libc")
    assert gap["unresolved"] == gap["rejected_slots"] == 1 and gap["deferred_slots"] == slots
    entry.write_bytes(image)

    def corrupt(offset, value, reason, scan_fails=True):
        with entry.open("r+b") as stream:
            stream.seek(offset)
            stream.write(struct.pack("<Q", value))
        result = compare(source)
        if scan_fails:
            assert result["entry_relocations"] == {"reason": reason}, result
        else:
            assert result["entry_relocations"]["total"] == ordinary + slots
        for mode in ("bare", "launch", "catalog"):
            assert result[mode]["reason"] == "eboot.bin:" + reason, result[mode]["reason"]
            assert result[mode]["counts"] is None and result[mode]["compact_relative_count"] is None
        with entry.open("r+b") as stream:
            stream.seek(offset)
            stream.write(image[offset:offset + 8])

    corrupt(jump - 24, base, "invalid_relative")
    corrupt(jump - 24, writable, "overlapping_relocations", scan_fails=False)
    corrupt(jump + 8, 8, "unsupported_plt_relative", scan_fails=False)
    corrupt(dynamic + 24, ordinary * 24 - 1, "invalid_rela")
    corrupt(dynamic + 56, base + jump + 1, "unbacked_address")
    corrupt(dynamic + 56, base + jump - 24, "overlapping_relocation_tables")
    corrupt(dynamic + 80, 7, "duplicate_relocation_tag")
    with entry.open("r+b") as stream:
        for i in range(257):
            stream.seek(start + i * 24 + 8)
            stream.write(struct.pack("<I", 1000 + i))
    assert compare(source)["entry_relocations"] == {"reason": "relocation_type_limit"}
    entry.write_bytes(image)
    # Exceed the aggregate budget with two individually backed tables.
    with entry.open("r+b") as stream:
        limit_end = start + ((1 << 21) + 1) * 24
        stream.truncate(limit_end)
        stream.seek(64 + 32)
        stream.write(struct.pack("<QQ", limit_end, limit_end))
        stream.seek(dynamic + 72)
        stream.write(struct.pack("<Q", limit_end - jump))
    assert compare(source)["entry_relocations"] == {"reason": "relocation_scan_limit"}
