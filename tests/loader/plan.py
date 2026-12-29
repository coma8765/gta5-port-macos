"""Build a transitive ELF graph independently of the production parser."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def assemble(root, llvm, name, source, *flags):
    with tempfile.NamedTemporaryFile(suffix=".o") as obj:
        subprocess.run(["/usr/bin/clang", "-target", "x86_64-unknown-none-elf", "-x", "assembler",
                        "-c", "-", "-o", obj.name], cwd=root, input=source, text=True, check=True)
        subprocess.run([Path(llvm) / "ld.lld", "-o", name, obj.name, *flags], cwd=root, check=True)


def strip_sections(root, name):
    # Leave the program headers and dynamic tables as the only layout information.
    data = bytearray((root / name).read_bytes())
    struct.pack_into("<Q", data, 40, 0)
    struct.pack_into("<HHH", data, 58, 0, 0, 0)
    (root / name).write_bytes(data)


def library(root, llvm, name, source, *flags):
    assemble(root, llvm, name, source, "-shared", "-soname", name, *flags)


def make_calls(root, llvm):
    """A callable provider and an object provider with the same SONAME."""
    llvm = Path(llvm).resolve()
    assemble(root, llvm, "object.so", """
        .data
        .global work, fixture_error, optional
        .type work,@object
        .type fixture_error,@object
        .type optional,@object
        work: .quad 1
        fixture_error: .quad 2
        optional: .quad 3
    """, "-shared", "-soname", "libfixture.so")
    library(root, llvm, "libfixture.so", """
        .text
        .global work, fixture_error
        .type work,@function
        .type fixture_error,@function
        work: ret
        fixture_error: ret
    """)
    caller = """
        .text
        .global _start
        _start:
            call work@PLT
            ret
    """
    assemble(root, llvm, "eboot.bin", caller, "-pie", "-z", "now", "libfixture.so")
    assemble(root, llvm, "lazy", caller, "-pie", "-z", "lazy", "libfixture.so")


def first_symbol_info(data):
    shoff, = struct.unpack_from("<Q", data, 40)
    count, = struct.unpack_from("<H", data, 60)
    dynsym, = (struct.unpack_from("<Q", data, h + 24)[0]
               for h in range(shoff, shoff + 64 * count, 64)
               if struct.unpack_from("<I", data, h + 4)[0] == 11)
    return dynsym + 24 + 4


def make_typed(root, llvm):
    # One dynamic import at index 1, with no DT_NEEDED fallback.
    flags = ("-pie", "-E", "--unresolved-symbols=ignore-all")
    for mode in ("now", "lazy"):
        assemble(root, llvm, mode, """
            .text
            .global _start
            _start: ret
            call work@PLT
        """, *flags, "-z", mode)
    start = """
        .text
        .global _start
        .type _start,@function
        _start: ret
    """
    library(root, llvm, "entry.so", start)
    # Keep _start preemptible so LLD retains a symbol-based relocation.
    for name, visibility, deps in (("hidden", 2, ()), ("hidden-guest", 2, ("--no-as-needed", "entry.so")),
                                   ("protected.so", 3, ("-soname", "protected.so"))):
        assemble(root, llvm, name, start + """
            .data
            .quad _start
        """, "-shared", "-e", "_start", *deps)
        image = bytearray((root / name).read_bytes())
        # Change visibility after linking to preserve the same R_X86_64_64.
        info = first_symbol_info(image)
        assert image[info:info+2] == bytes((0x12, 0))
        if name == "hidden":
            (root / "defined").write_bytes(image)
            image[info + 1] = 1  # STV_INTERNAL
            (root / "internal").write_bytes(image)
        image[info + 1] = visibility
        (root / name).write_bytes(image)

    library(root, llvm, "external.so", """
        .text
        ret
        .data
        .quad _start
    """)
    assemble(root, llvm, "protected-entry", start, "-shared", "-e", "_start",
             "--no-as-needed", "protected.so", "external.so")

    assemble(root, llvm, "pointer", """
        .text
        .global _start
        _start: ret
        .data
        .quad other
    """, *flags)
    assemble(root, llvm, "indirect", """
        .text
        .global _start
        _start:
            call *work@GOTPCREL(%rip)
            ret
    """, *flags)
    assemble(root, llvm, "got-data", """
        .text
        .global _start
        _start:
            mov work@GOTPCREL(%rip), %rax
            ret
    """, *flags)
    assemble(root, llvm, "mixed", """
        .text
        .global _start
        _start:
            call work@PLT
            ret
        .data
        .quad work
    """, *flags, "-z", "now")
    assemble(root, llvm, "typed-strong", """
        .text
        .global _start
        _start: ret
        .type optional,@object
        .data
        .quad optional - 3, optional, optional + 3
    """, *flags)

    # LLD folds undefined weak references here. Change STB_GLOBAL to STB_WEAK
    # after linking to retain all three R_X86_64_64 records.
    weak = bytearray((root / "typed-strong").read_bytes())
    info = first_symbol_info(weak)
    assert weak[info] == 0x11
    weak[info] = 0x21
    (root / "typed-weak").write_bytes(weak)

    # Redirect just the negative-addend write. The writable LOAD ends at
    # 0x33c8, and the ELF header is mapped read-only.
    rela = weak.index(struct.pack("<QQq", 0x33b0, (1 << 32) | 1, -3))
    for name, target in (("readonly", 0), ("cross-end", 0x33c1), ("overflow", 2**64 - 1)):
        struct.pack_into("<Q", weak, rela, target)
        (root / name).write_bytes(weak)


def make_native(root, llvm):
    # Ask LLD for six DT_NEEDED strings and slots. Reuse the second and
    # third slots in each triple as native module/library descriptors.
    deps = ("audio.prx", "AudioModule", "AudioLibrary", "time.prx", "TimeModule", "TimeLibrary")
    for dep in deps:
        library(root, llvm, dep, ".text\nret")
    assemble(root, llvm, "native", """
        .text
        .global _start
        _start:
            call PrintNumberXXXX@PLT
            call CurrentTimeXXXX@PLT
            ret
        .type SharedValueXXXX,@object
        .data
        .quad SharedValueXXXX, SharedValueXXXX, PrintNumberXXXX
    """, "-pie", "-E", "--unresolved-symbols=ignore-all", "-z", "lazy", "--no-as-needed", *deps)
    data = bytearray((root / "native").read_bytes())
    struct.pack_into("<H", data, 16, 0xfe10)
    phoff, = struct.unpack_from("<Q", data, 32)
    count, = struct.unpack_from("<H", data, 56)
    dynamic, = (struct.unpack_from("<Q", data, h + 8)[0]
                for h in range(phoff, phoff + count * 56, 56)
                if struct.unpack_from("<I", data, h)[0] == 2)
    needed = [dynamic + i * 16 for i in range(6)]
    assert all(struct.unpack_from("<Q", data, pos)[0] == 1 for pos in needed)
    for base, mod, lib in ((0, 4, 3), (3, 2, 0)):
        for slot, tag, key, version in ((1, 0x61000045, mod, 0x0102), (2, 0x61000049, lib, 7)):
            pos = needed[base + slot]
            offset, = struct.unpack_from("<Q", data, pos + 8)
            struct.pack_into("<QQ", data, pos, tag, key << 48 | version << 32 | offset)
    for name, suffix in ((b"PrintNumber", b"#D#E"), (b"SharedValue", b"#D#E"), (b"CurrentTime", b"#A#C")):
        assert name + b"XXXX" in data
        data = data.replace(name + b"XXXX", name + suffix)
    (root / "native").write_bytes(data)
    # Collapse the second dependency into a second library. Its descriptor
    # precedes the first library, and both ID namespaces use 63 independently.
    multi = bytearray(data)
    struct.pack_into("<H", multi, 7, 0x209)
    struct.pack_into("<H", multi, needed[1] + 14, 63)
    struct.pack_into("<H", multi, needed[2] + 14, 63)
    struct.pack_into("<H", multi, needed[5] + 14, 26)
    struct.pack_into("<H", multi, needed[5] + 12, 9)
    struct.pack_into("<Q", multi, needed[3], 0x60000001)
    struct.pack_into("<Q", multi, needed[4], 0x60000002)
    multi[needed[2]:needed[3]], multi[needed[5]:needed[5]+16] = (
        multi[needed[5]:needed[5]+16], multi[needed[2]:needed[3]])
    multi = multi.replace(b"#D#E", b"#-#-").replace(b"CurrentTime#A#C", b"PrintNumber#a#-")
    (root / "scoped").write_bytes(multi)
    (root / "scoped-unknown").write_bytes(multi.replace(b"#a#-", b"#b#-"))
    (root / "scoped-invalid").write_bytes(multi.replace(b"#a#-", b"#a!-"))
    (root / "scoped-eager").write_bytes(multi.replace(b"SharedValue#-#-", b"SharedValue#a#-"))
    for name, pos, fmt, value in (
            ("scoped-duplicate", needed[2] + 14, "H", 63),
            ("scoped-alias", needed[2] + 8, "I", struct.unpack_from("<I", multi, needed[5] + 8)[0]),
            ("scoped-wide", needed[2] + 14, "H", 64),
            ("scoped-legacy", needed[3], "Q", 0x6100000f),
            ("scoped-now", needed[3], "Q", 24)):
        variant = multi.copy()
        struct.pack_into("<" + fmt, variant, pos, value)
        (root / name).write_bytes(variant)
    # Reuse the two library strings and module string with local export
    # IDs independent of the caller. There is deliberately no DT_SONAME.
    provider = multi.copy()
    struct.pack_into("<H", provider, 16, 0xfe18)
    struct.pack_into("<Q", provider, needed[0], 0x60000003)
    for slot, tag, key in ((1, 0x61000043, 0), (2, 0x61000047, 63), (5, 0x61000047, 3)):
        struct.pack_into("<Q", provider, needed[slot], tag)
        struct.pack_into("<H", provider, needed[slot] + 14, key)
    (root / "provider").write_bytes(provider)
    # Supply real definitions for each requested import, in provider-local
    # namespaces. Make the code point into the executable LOAD.
    guest = provider.replace(b"#-#-", b"#D#A").replace(b"#a#-", b"#-#A")
    entry, = struct.unpack_from("<Q", guest, 24)
    first = first_symbol_info(guest)
    for i in range(3):
        offset = first + i * 24
        obj = guest[offset] == 0x11
        struct.pack_into("<BBHQ", guest, offset, 0x11 if obj else 0x12, 3, 1, 0x3560 if obj else entry)
    (root / "guest-provider").write_bytes(guest)
    for name, slot, offset, fmt, value in (
            ("duplicate", 3, 0, "Q", 0x61000043),
            ("legacy", 3, 0, "Q", 0x61000013),
            ("missing", 1, 0, "Q", 0x60000004),
            ("id", 1, 14, "H", 1),
            ("wide", 2, 14, "H", 64),
            ("collision", 2, 14, "H", 3),
            ("alias", 2, 8, "I", struct.unpack_from("<I", provider, needed[5] + 8)[0]),
            ("offset", 5, 8, "I", 0xffffffff)):
        variant = provider.copy()
        struct.pack_into("<" + fmt, variant, needed[slot] + offset, value)
        (root / ("provider-" + name)).write_bytes(variant)
    (root / "provider-unsafe").write_bytes(provider.replace(b"AudioModule", b"Audio/odule"))
    # The lazy call is the second PLT slot.
    pos = multi.index(struct.pack("<Q", 0x3598) + b"\x07\0\0\0")
    struct.pack_into("<q", multi, pos + 16, 1)
    (root / "scoped-addend").write_bytes(multi)
    # Change only st_other in each undefined .dynsym record. Cover a
    # matching function, a lazy-only call and a matching data provider.
    hidden = data.copy()
    first = first_symbol_info(data)
    for index, visibility in enumerate((1, 3, 2)):  # INTERNAL, PROTECTED, HIDDEN
        offset = first + index * 24
        assert data[offset + 1:offset + 4] == bytes(3)
        hidden[offset + 1] = visibility
    (root / "native-visibility").write_bytes(hidden)
    (root / "native-bad").write_bytes(data.replace(b"CurrentTime#A#C", b"CurrentTime#A#E"))
    struct.pack_into("<H", data, needed[4] + 14, 4)
    (root / "native-duplicate").write_bytes(data)


def offline_image(root, llvm, filename, names):
    # Two lazy functions and three declarations without relocation uses.
    assert len(names) == 4
    deps = [item for name in names for item in (name + ".prx", name, name + "Pad")]
    deps.append("policy")
    for dep in deps:
        library(root, llvm, dep, ".text\nret")
    assemble(root, llvm, filename, """
        .text
        .global _start
        _start: call MissingCallXXXX@PLT
                call AnotherCallXXXX@PLT
                ret
    """, "-pie", "--unresolved-symbols=ignore-all", "-z", "lazy", "--no-as-needed", *deps)
    data = bytearray((root / filename).read_bytes()).replace(b"MissingCallXXXX", b"MissingCall#D#A")
    data = data.replace(b"AnotherCallXXXX", b"AnotherCall#D#A")
    struct.pack_into("<H", data, 7, 0x209)
    struct.pack_into("<H", data, 16, 0xfe10)
    phoff, = struct.unpack_from("<Q", data, 32)
    count, = struct.unpack_from("<H", data, 56)
    dynamic, = (struct.unpack_from("<Q", data, h + 8)[0]
                for h in range(phoff, phoff + count * 56, 56)
                if struct.unpack_from("<I", data, h)[0] == 2)
    for i, name in enumerate(names):
        base = dynamic + i * 48
        assert all(struct.unpack_from("<Q", data, base + j * 16)[0] == 1 for j in range(3))
        offset, = struct.unpack_from("<Q", data, base + 24)
        version = 0x201 if name == "libSceSsl" else 0x101
        struct.pack_into("<QQQQ", data, base + 16, 0x61000045, i << 48 | version << 32 | offset,
                         0x61000049, (3 - i) << 48 | 1 << 32 | offset)
    policy = dynamic + len(names) * 48
    assert struct.unpack_from("<Q", data, policy)[0] == 1
    struct.pack_into("<QQ", data, policy, 0x60000001, 0)
    return data, dynamic, policy


def make_offline(root, llvm):
    for fixture, service in (("services", "libSceRemoteplay"), ("rudp", "libSceRudp")):
        names = [service, "libSceRtc", "libSceAudio3d", "libSceRandom"]
        data, _, policy = offline_image(root, llvm, fixture, names)
        (root / fixture).write_bytes(data)
        if fixture == "rudp":
            (root / "rudp-unused").write_bytes(data.replace(b"#D#A", b"#C#B"))
        else:
            for variant, suffix in (("rtc", b"#C#B"), ("audio", b"#B#C"), ("cross", b"#C#A")):
                (root / ("services-" + variant)).write_bytes(data.replace(b"AnotherCall#D#A", b"AnotherCall" + suffix))
        obj = data.copy()
        obj[first_symbol_info(obj)] = 0x11  # STB_GLOBAL | STT_OBJECT
        (root / (fixture + "-data")).write_bytes(obj)
        struct.pack_into("<Q", data, policy, 24)
        (root / (fixture + "-now")).write_bytes(data)

    names = ["libSceSsl", "libSceIme", "libSceRandom", "libSceContentExport"]
    data, dynamic, policy = offline_image(root, llvm, "offline", names)
    (root / "offline").write_bytes(data)
    ime = data.replace(b"AnotherCall#D#A", b"AnotherCall#C#B")
    (root / "offline-unused-call").write_bytes(ime)
    struct.pack_into("<Q", ime, policy, 24)
    (root / "offline-ime-now").write_bytes(ime)
    (root / "offline-cross").write_bytes(data.replace(b"#D#A", b"#C#A"))
    for name, pos, fmt, val in (
            ("offline-now", policy, "Q", 24),
            ("offline-wrong-version", dynamic + 48 + 44, "H", 2),
            ("offline-duplicate", dynamic + 48 + 46, "H", 3)):
        variant = data.copy()
        struct.pack_into("<" + fmt, variant, pos, val)
        (root / name).write_bytes(variant)


def make_bundled(root):
    """An eager dependency chain, with a second (lazy) root import."""
    def image(name="", exports=(), dep="", calls=(), revision=7, kind=2, tls=0, init=None):
        data = bytearray(8192)
        strings = bytearray(1)
        tags = [(12, 0x810)]

        def text(value):
            offset = len(strings)
            strings.extend(value.encode() + b"\0")
            return offset

        def tag(key, local_id, version, label):
            tags.append((key, local_id << 48 | version << 32 | text(label)))

        # The importer's library B, module C refer to library D, module A
        # in the provider. The direct initializer and exports have RX bytes.
        data[0x800:0x840] = b"\xc3" * 64
        if name:
            tags.append((14, text(name + ".prx")))
            tag(0x61000043, 0, 0x102, name)
            tag(0x61000047, 3, revision, name + "Library")
        for i, nid in enumerate(exports, 1):
            struct.pack_into("<IBBHQQ", data, 0x500 + 24*i, text(nid + "#D#A"),
                             0x10 | kind, 0, 1, 0x820 + i, 1)
        if dep:
            tags.append((1, text(dep + ".prx")))
            tag(0x61000045, 2, 0x102, dep)
            tag(0x61000049, 1, 7, dep + "Library")
            for i, nid in enumerate(calls):
                index = len(exports) + i + 1
                struct.pack_into("<IB", data, 0x500 + 24*index, text(nid + "#B#C"), 0x12)
                struct.pack_into("<QQq", data, 0x700 + 24*i, 0x1000 + 8*i, index << 32 | (6 + i), 0)
            tags.extend([(7, 0x700), (8, 24), (9, 24)])
            if len(calls) == 2:
                tags.extend([(23, 0x718), (2, 24), (20, 7)])
        if init is not None:
            assert not dep
            tags.extend([(25, 0x1000), (27, 8), (7, 0x700), (8, 24), (9, 24)])
            struct.pack_into("<QQq", data, 0x700, 0x1000, 8, init)
        data[0x400:0x400 + len(strings)] = strings
        struct.pack_into("<II", data, 0x600, 1, 1 + len(exports) + len(calls))
        tags.extend([(5, 0x400), (10, len(strings)), (6, 0x500), (11, 24), (4, 0x600), (0, 0)])
        for i, pair in enumerate(tags):
            struct.pack_into("<QQ", data, 0x200 + 16*i, *pair)
        headers = [(1, 5, 0, 4096), (1, 6, 4096, 4096), (2, 4, 0x200, 16*len(tags))]
        if tls:
            headers.append((7, 4, 0x1100, 8))
        struct.pack_into("<16sHHIQQQIHHHHHH", data, 0, b"\x7fELF\x02\x01\x01\x09\x02",
                         0xfe18 if name else 0xfe10, 62, 1, 0x800, 64, 0, 0, 64, 56, len(headers), 0, 0, 0)
        for i, (typ, flags, at, size) in enumerate(headers):
            struct.pack_into("<IIQQQQQQ", data, 64 + 56*i, typ, flags, at, at, at, size,
                             tls if typ == 7 else size, 8)
        return data

    audio = ("PrintNumber", "CurrentTime")
    clock = ("ReadCounter",)
    (root / "bundle-main").write_bytes(image(dep="audio", calls=audio))
    (root / "bundle-plugin").write_bytes(image("plugin", ("PluginEntry",), "audio", audio))
    child = image("audio", audio, "time", clock)
    (root / "bundle-audio").write_bytes(child)
    struct.pack_into("<Q", child, 0x700, 0x800)  # eager write into text
    (root / "bundle-readonly").write_bytes(child)
    leaf = image("time", clock)
    (root / "bundle-time").write_bytes(leaf)
    (root / "bundle-time-soname").write_bytes(leaf.replace(b"time.prx", b"tyme.prx"))
    (root / "bundle-time-library").write_bytes(leaf.replace(b"timeLibrary", b"tymeLibrary"))
    (root / "bundle-time-nid").write_bytes(leaf.replace(b"ReadCounter", b"AnotherCall"))
    (root / "bundle-time-version").write_bytes(image("time", clock, revision=8))
    (root / "bundle-time-data").write_bytes(image("time", clock, kind=1))
    (root / "bundle-time-init").write_bytes(image("time", clock, init=0x1000))
    (root / "bundle-time-repeat").write_bytes(image("time", clock, init=0x810))
    (root / "bundle-time-tls").write_bytes(image("time", clock, tls=16))
    (root / "bundle-time-excess").write_bytes(image("time", clock, tls=(1 << 20) + 1))
    (root / "bundle-time-cycle").write_bytes(image("time", clock, "audio", audio[:1]))


def make_compact(root, name, count, dependency_tag=0):
    # ET_DYN, RX table storage and a separate writable BSS. Reverse the
    # ordinary records so sorting must keep each signed addend with its slot.
    start, slots = 4096, 0x4000000
    jump = start + count * 24
    size = jump + 24
    data = bytearray(size)
    struct.pack_into("<16sHHIQQQIHHHHHH", data, 0, b"\x7fELF\x02\x01\x01", 3, 62, 1,
                     512, 64, 0, 0, 64, 56, 3, 0, 0, 0)
    data[512] = 0xc3
    strings = b"\0work\0child.so\0"
    data[640:640 + len(strings)] = strings
    struct.pack_into("<IBBHQQ", data, 704 + 24, 1, 0x12, 0, 0, 0, 0)
    struct.pack_into("<5I", data, 768, 1, 2, 1, 0, 0)
    tags = [(7, start), (8, count * 24), (9, 24), (23, jump), (2, 24), (20, 7),
            (5, 640), (10, len(strings)), (6, 704), (11, 24), (4, 768),
            (dependency_tag, 6), (0, 0)]
    for i, tag in enumerate(tags):
        struct.pack_into("<QQ", data, 256 + i * 16, *tag)
    for i, (kind, flags, offset, addr, length, memory) in enumerate([
            (1, 5, 0, 0, size, size),
            (1, 6, 0, slots, 0, (count + 3) * 8),
            (2, 4, 256, 256, len(tags) * 16, len(tags) * 16)]):
        struct.pack_into("<IIQQQQQQ", data, 64 + i * 56, kind, flags, offset, addr, addr,
                         length, memory, 8)
    for i in range(count):
        struct.pack_into("<QQq", data, start + i * 24, slots + 8 * (count - i), 8, -i - 1)
    struct.pack_into("<QQq", data, jump, slots + (count + 1) * 8, (1 << 32) | 7, 0)
    (root / name).write_bytes(data)


def generate(root, llvm):
    make_offline(root, llvm)
    make_bundled(root)
    make_compact(root, "compact", 65537)
    limit = 1 << 21
    make_compact(root, "compact-main", limit // 2, 1)  # DT_NEEDED
    make_compact(root, "compact-child", limit // 2 + 1, 14)  # DT_SONAME
    make_compact(root, "compact-limit", limit)
    make_native(root, llvm)
    make_typed(root, llvm)
    calls = root / "calls"
    calls.mkdir()
    make_calls(calls, llvm)
    # Distinguish symbol kind from backing permissions independently.
    for name, section, kind in (("text-object.so", ".text", "object"),
                                ("data-function.so", ".data", "function")):
        assemble(calls, llvm, name, f"""
            {section}
            .global work
            .type work,@{kind}
            work: .byte 0
        """, "-shared", "-soname", "libfixture.so")
    for name, binding in (("weak", ".weak"), ("strong", ".global")):
        assemble(calls, llvm, name, f"""
            .text
            .global _start
            {binding} optional
            _start:
                mov optional@GOTPCREL(%rip), %rax
                ret
            .data
            .quad optional + 3
        """, "-pie", "object.so")
    library(root, llvm, "child.so", """
        .text
        .global work
        .type work,@function
        work: ret
        .data
        .quad service + 3
        .quad work
        .bss
        .space 128
    """, "--hash-style=gnu")
    library(root, llvm, "libfixture.so", """
        .text
        .global fixture_error
        .type fixture_error,@function
        fixture_error:
            call work@PLT
            call lazy@PLT
            ret
    """, "child.so")
    for name in ("libfixture.so", "child.so"):
        strip_sections(root, name)


if __name__ == "__main__":
    test, fixtures, llvm = sys.argv[1:]
    with tempfile.TemporaryDirectory() as tmp:
        generate(Path(tmp), Path(llvm))
        subprocess.run([test, fixtures, tmp], check=True)
