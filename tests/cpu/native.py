"""Generate a native-style entry that owns its initializer and calls a PLT slot."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "loader"))
from plan import assemble


def stub_libraries(llvm):
    # All dependencies use the same assembly and link options. Only their
    # SONAMEs differ. Keep immutable bytes local to this toolchain and run.
    linker = Path(llvm).resolve() / "ld.lld"
    obj = None
    images = {}

    def write(root, names):
        nonlocal obj
        with tempfile.TemporaryDirectory(dir=root) as scratch:
            work = Path(scratch)
            if obj is None:
                subprocess.run(["/usr/bin/clang", "-target", "x86_64-unknown-none-elf",
                                "-x", "assembler", "-c", "-", "-o", "stub.o"],
                               cwd=work, input=b".text\nret", check=True)
                obj = (work / "stub.o").read_bytes()
            else:
                (work / "stub.o").write_bytes(obj)
            for name in names:
                if name not in images:
                    subprocess.run([linker, "-o", name, "stub.o", "-shared", "-soname", name],
                                   cwd=work, check=True)
                    images[name] = (work / name).read_bytes()
                (root / name).write_bytes(images[name])

    return write


def native_imports(data, intent, video, user, pad):
    # Per module, keep DT_NEEDED and repurpose two extra dependency slots
    # for the module and library descriptors.
    phoff, = struct.unpack_from("<Q", data, 32)
    count, = struct.unpack_from("<H", data, 56)
    dynamic, = (struct.unpack_from("<Q", data, h + 8)[0]
                for h in range(phoff, phoff + count * 56, 56)
                if struct.unpack_from("<I", data, h)[0] == 2)
    descriptors = [(4, 3)]
    if intent:
        descriptors.extend([(12, 11), (11, 10)])
    if video:
        descriptors.append((5, 4))
    if user:
        descriptors.append((13, 12))
    if pad:
        descriptors.extend([(9, 8), (7, 6), (3, 2), (14, 13), (15, 14), (16, 15), (6, 5), (2, 1), (1, 0), (10, 9)])
    for i, (module, library_id) in enumerate(descriptors):
        base = dynamic + 48 * i
        assert all(struct.unpack_from("<Q", data, base + j * 16)[0] == 1 for j in range(3))
        offset, = struct.unpack_from("<Q", data, base + 24)
        struct.pack_into("<QQ", data, base + 16, 0x61000045, module << 48 | 0x101 << 32 | offset)
        # SaveDataDialog uses different module and library names.
        if module == 16:
            offset, = struct.unpack_from("<Q", data, base + 40)
        struct.pack_into("<QQ", data, base + 32, 0x61000049, library_id << 48 | 1 << 32 | offset)
    for symbol, nid in ((b"FirstImportXXXX", b"bzQExy189ZI#D#E"),
                        (b"ExitHandlerXXXX", b"8G2LB+A3rzg#D#E"),
                        (b"FillServiceXXXX", b"8zTFvBIAIN8#D#E"),
                        (b"GameIntentXXXXX", b"m87BHxt-H60#L#M"),
                        (b"VideoOpenXXXXXX", b"Up36PTk687E#K#L"),
                        (b"UserInitializeX", b"j3YMu1MVNNo#E#F"),
                        (b"PadInitXXXXXXXX", b"hv1luiJrqQM#M#N"),
                        (b"InitialUserXXXX", b"CdWp0oHWGr0#E#F"),
                        (b"PadOpenXXXXXXXX", b"xk0AcarP3V4#M#N"),
                        (b"ControllerInfoX", b"gjP9-KQzoUk#M#N"),
                        (b"CopyServiceXXXX", b"Q3VBxCXhUHs#D#E"),
                        (b"SysmoduleLoadXX", b"g8cM39EUZ6o#I#J"),
                        (b"Ngs2QueryXXXXXX", b"pgFAiLR5qT4#G#H"),
                        (b"MallocServiceXX", b"gQX+4GDQjpM#D#E"),
                        (b"EagerMallocXXXX", b"gQX+4GDQjpM#D#E"),
                        (b"Ngs2CreateXXXXX", b"koBbCMvOKWw#G#H"),
                        (b"RackQueryXXXXXX", b"0eFLVCfWVds#G#H"),
                        (b"RackCreateXXXXX", b"cLV4aiT9JpA#G#H"),
                        (b"RackGetInfoXXXX", b"M4LYATRhRUE#G#H"),
                        (b"GetVoiceHandleX", b"MwmHz8pAdAo#G#H"),
                        (b"VoiceControlXXX", b"uu94irFOGpA#G#H"),
                        (b"VoiceRunXXXXXXX", b"AbYvTOZ8Pts#G#H"),
                        (b"PthreadAttrInit", b"nsYoNRywwNg#C#D"),
                        (b"ThreadStackSize", b"UTXzJbWhhTE#C#D"),
                        (b"ThreadCreateXXX", b"6UgtwV+0zb4#C#D"),
                        (b"ThreadDestroyXX", b"62KCwEMmzcM#C#D"),
                        (b"StringCopyXXXXX", b"SfQIZcqvvms#D#E"),
                        (b"SaveDataInitXXX", b"TywrFKCoLGY#N#O"),
                        (b"CommonInitXXXXX", b"uoUpLGNkygk#O#P"),
                        (b"SaveDialogInitX", b"s9e3+YpRnzw#P#Q"),
                        (b"SaveMountXXXXXX", b"ZP4e7rlzOUk#N#O"),
                        (b"PathFormatXXXXX", b"eLdDw6l0-bU#D#E"),
                        (b"SaveStatXXXXXXX", b"eV9wAD2riIA#C#D"),
                        (b"SaveUnmountXXXX", b"uW4vfTwMQVo#N#O"),
                        (b"UdsInitializeXX", b"sjaobBgqeB4#F#G"),
                        (b"UdsContextXXXXX", b"5zBnau1uIEo#F#G"),
                        (b"UdsHandleXXXXXX", b"hT0IAEvN+M0#F#G"),
                        (b"UdsRegisterXXXX", b"tpFJ8LIKvPw#F#G"),
                        (b"ProtectDataXXXX", b"vSMAm3cxYTY#C#D"),
                        (b"AgcInitXXXXXXXX", b"23LRUSvYu1M#B#C"),
                        (b"AgcNextXXXXXXXX", b"2JtWUUiYBXs#B#C"),
                        (b"AgcInternalXXXX", b"wRbq6ZjNop4#B#C"),
                        (b"AgcTrinityXXXXX", b"BfBDZGbti7A#B#C"),
                        (b"RegistrationXXX", b"AOLcoIkQDgM#A#B"),
                        (b"KernelDirectXXX", b"B+vc2AO2Zrc#C#D"),
                        (b"DirectLabelXXXX", b"xEszJVGpybs#D#E"),
                        (b"DirectMapXXXXXX", b"NcaWUxfMNIQ#C#D"),
                        (b"DriverQueryXXXX", b"F0ZXt5q0ZTA#A#B"),
                        (b"DriverLengthXXX", b"uJziRsODk1c#A#B"),
                        (b"VideoAttrXXXXXX", b"PjS5uASwcV8#K#L"),
                        (b"VideoBuffersXXX", b"rKBUtgRrtbk#K#L"),
                        (b"CompareXXXXXXXX", b"Ovb2dSJOAuE#D#E"),
                        (b"ShaderCreateXXX", b"f3dg2CSgRKY#B#C"),
                        (b"CounterFreqXXXX", b"BNowx2l588E#C#D"),
                        (b"SystemStatusXXX", b"rPo6tV8D9bM#J#K"),
                        (b"OperatorNewXXXX", b"fJnpuVVBbKk#D#E"),
                        (b"PadConstructXXX", b"dGYo9mE8K2A#D#E"),
                        (b"PadLaunchXXXXXX", b"xZqiZvmcp9k#D#E"),
                        (b"PadReleaseXXXXX", b"a-z7wxuYO2E#D#E"),
                        (b"PadDestroyXXXXX", b"gjLRZgfb3i0#D#E"),
                        (b"FreeServiceXXXX", b"tIhsqj0qsFE#D#E"),
                        (b"OperatorDeleteX", b"z+P+xCnWLBk#D#E"),
                        (b"WorkerJoinXXXXX", b"YvmY5Jf0VYU#D#E"),
                        (b"WorkerSelfXXXXX", b"np6xXcXEnXE#D#E"),
                        (b"ReallocServiceX", b"Y7aJ1uydPMo#D#E"),
                        (b"HideSplashXXXXX", b"Vo5V8KAwCmk#J#K")):
        data = data.replace(symbol, nid)
    return data


def route_calls():
    # Each destination comes from a handle returned by an earlier guest call.
    # The reverb link must be established before playing the third submixer voice.
    links = [(0x2000, 0x740), (0x2001, 0x740), (0x2002, 0x720),
             (0x3000, 0x740), (0x2003, 0x750), (0x2004, 0x748)]
    site = 0x7d0
    code = []
    for index, (producer, target) in enumerate(links):
        route = 0x62000a20 + index * 32
        code.append(f"""
            mov {0x62000000 + target:#x}, %rcx
            mov %rcx, {route + 16:#x}
            mov ${producer:#x}, %edi
            mov ${route:#x}, %esi
            .org {site:#x}, 0x90
            call VoiceControlXXX@PLT
            test %eax, %eax
            jne fail
        """)
        site += 0x30
        if producer == 0x2002:
            continue
        play = 0x2002 if producer == 0x3000 else producer
        code.append(f"""
            mov ${play:#x}, %edi
            mov $0x62000a00, %esi
            mov $1, %edx
            .org {site:#x}, 0x90
            call VoiceRunXXXXXXX@PLT
            test %eax, %eax
            jne fail
        """)
        site += 0x30
    return "".join(code)


def shader_mapping(site, index, label, output, source, size):
    offset = 0x4640000 + (index - 6) * 65536
    return f"""
            mov $65536, %edi
            mov $65536, %esi
            mov $12, %edx
            mov %rsp, %rcx
            .org {site:#x}, 0x90
            call KernelDirectXXX@PLT
            test %eax, %eax
            jne fail
            cmpq ${offset:#x}, (%rsp)
            jne fail
            mov ${label:#x}, %edi
            mov $32, %esi
            mov $0x620017a0, %edx
            mov ${index}, %ecx
            mov $64, %r8d
            xor %eax, %eax
            .org {site + 0x40:#x}, 0x90
            call DirectLabelXXXX@PLT
            cmp $13, %eax
            jne fail
            mov ${output:#x}, %edi
            mov $65536, %esi
            mov $50, %edx
            xor %ecx, %ecx
            mov (%rsp), %r8
            mov $65536, %r9d
            movq ${label:#x}, (%rsp)
            .org {site + 0x80:#x}, 0x90
            call DirectMapXXXXXX@PLT
            test %eax, %eax
            jne fail
            mov {output:#x}, %rdi
            cmp ${0x52000000 + offset:#x}, %rdi
            jne fail
            mov ${source:#x}, %esi
            mov ${size}, %edx
            .org {site + 0xb0:#x}, 0x90
            call CopyServiceXXXX@PLT
            cmp ${0x52000000 + offset:#x}, %rax
            jne fail
    """


def make_native(root, llvm, libc=False, constructors=False, intent=False, video=False, user=False,
                pad=False, return_probe=None, *, stubs=None):
    frameless = return_probe == 0x5000
    flags = []
    if libc or return_probe:
        deps = ("libc.prx", "libc", "spare")
        if intent:
            deps += ("libSceNpGameIntent.prx", "libSceNpGameIntent", "spare2",
                     "libSceVideoOut.prx", "libSceVideoOut", "spare3")
        if video:
            deps += ("libSceUserService.prx", "libSceUserService", "spare4")
        if user:
            deps += ("libScePad.prx", "libScePad", "spare5")
        if pad:
            deps += ("libSceSysmodule.prx", "libSceSysmodule", "spare6",
                     "libSceNgs2.prx", "libSceNgs2", "spare7",
                     "libkernel.prx", "libkernel", "spare8",
                     "libSceSaveData.native.prx", "libSceSaveData_native", "spare9",
                     "libSceCommonDialog.prx", "libSceCommonDialog", "spare10",
                     "libSceSaveDataDialog.native.prx", "libSceSaveDataDialog", "libSceSaveDataDialog.native",
                     "libSceNpUniversalDataSystem.prx", "libSceNpUniversalDataSystem", "spare11",
                     "libSceAgc.prx", "libSceAgc", "spare12",
                     "libSceAgcDriver.prx", "libSceAgcDriver", "spare13",
                     "libSceSystemService.prx", "libSceSystemService", "spare14")
        if stubs is None:
            stubs = stub_libraries(llvm)
        stubs(root, deps)
        flags = ["--no-as-needed", *deps]
    assemble(root, llvm, "eboot.bin", f"""
        .text
        .global _start, begin
        .if {int(return_probe == 0x9000)}
            # Move the entry and change PLT order and count without executing this call.
            call FillServiceXXXX@PLT
            .p2align 5
        .endif
        _start:
        .if {int(frameless)}
            push %r12
            push %rbx
            push %r13
            lea 8(%rdi), %r13
            mov %rsi, %rbx
            mov (%rdi), %r12d
            .byte 0x66, 0x90
            .fill 31, 1, 0x90
        .else
            push %rbp
            mov %rsp, %rbp
            push %r15
            push %r14
            push %rbx
            push %rax
            mov (%rdi), %r14d
            mov %rsi, %rbx
            lea 8(%rdi), %r15
        .endif
            call {"FirstImportXXXX" if libc or return_probe else "probe"}@PLT
            mov %rbx, %rdi
            call {"ExitHandlerXXXX@PLT" if libc else "check_callback"}
            lea {"exit_callback" if libc else "marker"}(%rip), %rdi
            call {"ExitHandlerXXXX@PLT" if libc else "check_marker"}
            call begin
        .if {int(libc)}
            mov %r14d, %edi
            mov %r15, %rsi
            xor %edx, %edx
            call guest_main
            ud2
        guest_main:
            cmp $1, %edi
            jne bad_args
            test %edx, %edx
            jne bad_args
            mov (%rsi), %rax
            cmpb $'e', (%rax)
            jne bad_args
            cmpq $0, 8(%rsi)
            jne bad_args
        .if {int(constructors)}
            jmp main_fills
        .else
            incl marker(%rip)
            ud2
        .endif
        bad_args:
            int3
            # Keep exit_callback and begin at the same offsets in both variants.
            .org 0x69, 0x90
        .else
            mov marker(%rip), %eax
        .if {int(bool(return_probe))}
            # Signal the post-RET marker through a distinct deferred boundary.
            call ExitHandlerXXXX@PLT
        .endif
            int3
            ud2
        check_callback:
            cmp $0x70000001, %rdi
            jne fail
            cmp $2, {"%r12d" if frameless else "%r14d"}
            jne fail
            mov ({"%r13" if frameless else "%r15"}), %rax
            cmpb $'a', (%rax)
            jne fail
            mov %fs:0, %rax
            cmp $0x60000000, %rax
            jne fail
            ret
        check_marker:
            cmpl $0, (%rdi)
            jne fail
        .endif
        exit_callback:
            ret
        begin:
        .if {int(constructors)}
            push %rbx
            sub $16, %rsp
            lea ctor_one(%rip), %rax
            lea ctor_two(%rip), %rbx
            jmp invoke
        fail:
            ud2
            .org 0x90, 0x90
        invoke:
            call *%rax
            test %rbx, %rbx
            jz done
            mov %rbx, %rax
            xor %ebx, %ebx
            jmp invoke
        done:
            add $16, %rsp
            pop %rbx
            ret
            .org 0xb0, 0x90
        ctor_one:
            sub $8, %rsp
            mov $0x62000000, %edi
            mov $0x11, %esi
            mov $1, %edx
            call FillServiceXXXX@PLT
            add $8, %rsp
            cmp $0x62000000, %rax
            jne fail
            ret
            .org 0xe0, 0x90
        ctor_two:
            cmpb $0x11, 0x62000000
            jne fail
            movb $0x22, 0x62000001
            ret
            .org 0x100, 0x90
        main_fills:
            sub $8, %rsp
            mov $0x62000011, %edi
            xor %esi, %esi
            mov $3, %edx
            call FillServiceXXXX@PLT
            mov $0x6200001a, %edi
            xor %esi, %esi
            mov $5, %edx
            call FillServiceXXXX@PLT
        .if {int(intent)}
            mov $0x62000040, %edi
            movq $40, (%rdi)
            .org 0x138, 0x90
            call GameIntentXXXXX@PLT
            cmp 0x62000070, %eax
            jne fail
            mov $255, %edi
            xor %esi, %esi
            xor %edx, %edx
            xor %ecx, %ecx
            .org 0x160, 0x90
            call VideoOpenXXXXXX@PLT
        .if {int(video)}
            mov %eax, 0x62000080
            cmp $1, %eax
            jne fail
            mov $0x62000088, %edi
            xor %esi, %esi
            mov $4, %edx
            .org 0x188, 0x90
            call FillServiceXXXX@PLT
            mov $0x62000088, %edi
            cmpq %rdi, %rax
            jne fail
            cmpl $0, (%rdi)
            jne fail
            .org 0x1aa, 0x90
            movl $700, (%rdi)
            .org 0x1b0, 0x90
            call UserInitializeX@PLT
        .if {int(user)}
            test %eax, %eax
            jne fail
            cmpl $700, 0x62000088
            jne fail
            .org 0x1d0, 0x90
            call PadInitXXXXXXXX@PLT
        .if {int(not pad)}
            .org 0x1e0, 0x90
        terminal_fill:
            mov %rsp, %rdi
            mov $7, %esi
            mov $8, %edx
            .org 0x1f0, 0x90
            call FillServiceXXXX@PLT
            add $8, %rsp
            ret
        .endif
        .if {int(pad)}
            test %eax, %eax
            jne fail
            .org 0x1e0, 0x90
            mov $0x62000090, %edi
            call InitialUserXXXX@PLT
            test %eax, %eax
            jne fail
            mov 0x62000090, %edi
            cmp $1, %edi
            jne fail
            xor %esi, %esi
            xor %edx, %edx
            xor %ecx, %ecx
            .org 0x210, 0x90
            call PadOpenXXXXXXXX@PLT
            cmp $1, %eax
            jne fail
            mov %eax, %edi
            .org 0x224, 0x90
            mov $0x62000100, %esi
            .org 0x230, 0x90
            call ControllerInfoX@PLT
            test %eax, %eax
            jne fail
            mov $0x62000100, %esi
            cmpb $1, 12(%rsi)
            jne fail
            .org 0x250, 0x90
            mov $0x62000140, %edi
            mov $28, %edx
            .org 0x260, 0x90
            call CopyServiceXXXX@PLT
            cmp $0x62000140, %rax
            jne fail
            cmpb $1, 12(%rax)
            jne fail
            .org 0x280, 0x90
            mov $11, %edi
            .org 0x288, 0x90
            call SysmoduleLoadXX@PLT
            test %eax, %eax
            jne fail
            .org 0x298, 0x90
            mov $0, %edi
            mov $0x62000180, %esi
            .org 0x2a8, 0x90
            call Ngs2QueryXXXXXX@PLT
            test %eax, %eax
            jne fail
            mov 0x62000188, %rdi
            cmp $65682, %rdi
            jne fail
            .org 0x2d0, 0x90
            call MallocServiceXX@PLT
            test %rax, %rax
            je fail
            mov %rax, 0x62000180
            movb $0x5a, 65681(%rax)
            xor %edi, %edi
            mov $0x62000180, %esi
            mov $0x62000280, %edx
            .org 0x300, 0x90
            call Ngs2CreateXXXXX@PLT
            test %eax, %eax
            jne fail
            cmpq $1, 0x62000280
            jne fail
            mov $4096, %edi
            xor %esi, %esi
            mov $0x62000180, %edx
            .org 0x330, 0x90
            call RackQueryXXXXXX@PLT
            test %eax, %eax
            jne fail
            mov 0x62000188, %rdi
            cmp $4278, %rdi
            jne fail
            .org 0x360, 0x90
            call MallocServiceXX@PLT
            test %rax, %rax
            je fail
            mov %rax, 0x62000180
            mov 0x62000280, %rdi
            mov $4096, %esi
            xor %edx, %edx
            mov $0x62000180, %ecx
            mov $0x62000290, %r8d
            .org 0x3a0, 0x90
            call RackCreateXXXXX@PLT
            test %eax, %eax
            jne fail
            cmpq $2, 0x62000290
            jne fail
            mov $0x62000500, %edi
            mov $0x62000400, %esi
            mov $200, %edx
            .org 0x3d0, 0x90
            call CopyServiceXXXX@PLT
            cmp $0x62000500, %rax
            jne fail
            mov $8192, %edi
            mov %rax, %rsi
            mov $0x62000180, %edx
            .org 0x400, 0x90
            call RackQueryXXXXXX@PLT
            test %eax, %eax
            jne fail
            mov 0x62000188, %rdi
            cmp $262, %rdi
            jne fail
            .org 0x430, 0x90
            call MallocServiceXX@PLT
            test %rax, %rax
            je fail
            mov %rax, 0x62000180
            mov 0x62000280, %rdi
            mov $8192, %esi
            mov $0x62000500, %edx
            mov $0x62000180, %ecx
            mov $0x620002a0, %r8d
            .org 0x470, 0x90
            call RackCreateXXXXX@PLT
            test %eax, %eax
            jne fail
            mov 0x620002a0, %rdi
            cmp $3, %rdi
            jne fail
            mov $0x62000600, %esi
            mov $232, %edx
            .org 0x4a0, 0x90
            call RackGetInfoXXXX@PLT
            test %eax, %eax
            jne fail
            cmpl $5, 0x620006a4
            jne fail
            xor %r12d, %r12d
        voice_loop:
            mov 0x62000640, %rdi
            mov %r12d, %esi
            mov $0x62000700, %edx
            .org 0x4d0, 0x90
            call GetVoiceHandleX@PLT
            test %eax, %eax
            jne fail
            mov 0x62000700, %rdi
            lea 0x2000(%r12), %rcx
            cmp %rcx, %rdi
            jne fail
            mov $0x62000800, %esi
            .org 0x500, 0x90
            call VoiceControlXXX@PLT
            test %eax, %eax
            jne fail
            inc %r12d
            cmp 0x620006a4, %r12d
            jb voice_loop
            mov $8193, %edi
            xor %esi, %esi
            mov $0x62000180, %edx
            .org 0x530, 0x90
            call RackQueryXXXXXX@PLT
            test %eax, %eax
            jne fail
            mov 0x62000188, %rdi
            cmp $198, %rdi
            jne fail
            .org 0x560, 0x90
            call MallocServiceXX@PLT
            test %rax, %rax
            je fail
            mov %rax, 0x62000180
            mov 0x62000280, %rdi
            mov $8193, %esi
            xor %edx, %edx
            mov $0x62000180, %ecx
            mov $0x620002b0, %r8d
            .org 0x5a0, 0x90
            call RackCreateXXXXX@PLT
            test %eax, %eax
            jne fail
            mov 0x620002b0, %rdi
            cmp $4, %rdi
            jne fail
            xor %esi, %esi
            mov $0x62000720, %edx
            .org 0x5d0, 0x90
            call GetVoiceHandleX@PLT
            test %eax, %eax
            jne fail
            mov 0x62000720, %rdi
            cmp $0x3000, %rdi
            jne fail
            mov $0x62000820, %esi
            .org 0x600, 0x90
            call VoiceControlXXX@PLT
            test %eax, %eax
            jne fail
            mov $0x62000988, %edi
            mov $0x62000900, %esi
            mov $88, %edx
            .org 0x630, 0x90
            call CopyServiceXXXX@PLT
            cmp $0x62000988, %rax
            jne fail
            mov 0x62000720, %rdi
            lea -8(%rax), %rsi
            .org 0x660, 0x90
            call VoiceControlXXX@PLT
            test %eax, %eax
            jne fail
            mov 0x62000720, %rdi
            mov $0x62000a00, %esi
            mov $1, %edx
            .org 0x690, 0x90
            call VoiceRunXXXXXXX@PLT
            test %eax, %eax
            jne fail
            mov $0x62000c00, %edi
            mov $0x62000b00, %esi
            mov $184, %edx
            .org 0x6c0, 0x90
            call CopyServiceXXXX@PLT
            cmp $0x62000c00, %rax
            jne fail
            mov $12288, %edi
            mov %rax, %rsi
            mov $0x62000180, %edx
            .org 0x6f0, 0x90
            call RackQueryXXXXXX@PLT
            test %eax, %eax
            jne fail
            mov 0x62000188, %rdi
            cmp $230, %rdi
            jne fail
            .org 0x720, 0x90
            call MallocServiceXX@PLT
            test %rax, %rax
            je fail
            mov %rax, 0x62000180
            mov 0x62000280, %rdi
            mov $12288, %esi
            mov $0x62000c00, %edx
            mov $0x62000180, %ecx
            mov $0x620002c0, %r8d
            .org 0x760, 0x90
            call RackCreateXXXXX@PLT
            test %eax, %eax
            jne fail
            xor %r12d, %r12d
        mastering_loop:
            mov 0x620002c0, %rdi
            cmp $5, %rdi
            jne fail
            mov %r12d, %esi
            lea 0x62000740(,%r12,8), %rdx
            .org 0x790, 0x90
            call GetVoiceHandleX@PLT
            test %eax, %eax
            jne fail
            inc %r12d
            cmp $3, %r12d
            jb mastering_loop
            {route_calls()}
            xor %r12d, %r12d
        master_setup:
            mov 0x62000740(,%r12,8), %rdi
            mov $0x62000ae0, %esi
            cmp $1, %r12d
            jne master_setup_call
            add $16, %esi
        master_setup_call:
            .org 0x9e0, 0x90
            call VoiceControlXXX@PLT
            test %eax, %eax
            jne fail
            inc %r12d
            cmp $3, %r12d
            jb master_setup
            xor %r12d, %r12d
            mov $0x62000d00, %r13d
        master_output:
            mov 0x62000740(,%r12,8), %rdi
            mov %r13, %rsi
            mov %r12d, 8(%rsi)
            .org 0xa20, 0x90
            call VoiceControlXXX@PLT
            test %eax, %eax
            jne fail
            mov 0x62000740(,%r12,8), %rdi
            mov $0x62000a00, %esi
            mov $1, %edx
            .org 0xa50, 0x90
            call VoiceRunXXXXXXX@PLT
            test %eax, %eax
            jne fail
            inc %r12d
            add $16, %r13d
            cmp $3, %r12d
            jb master_output
            mov $0x62000e00, %edi
            jmp attr_call
            .org 0xa78, 0x90
        worker_entry:
            ud2
        attr_call:
            .org 0xa80, 0x90
            call PthreadAttrInit@PLT
            test %eax, %eax
            jne fail
            mov $0x62000e00, %edi
            cmpq $1, (%rdi)
            jne fail
            mov $262144, %esi
            .org 0xab0, 0x90
            call ThreadStackSize@PLT
            test %eax, %eax
            jne fail
            mov $0x62000e10, %edi
            mov $0x62000e00, %esi
            lea worker_entry(%rip), %rdx
            xor %ecx, %ecx
            mov $0x62000e40, %r8d
            .org 0xaf0, 0x90
            call ThreadCreateXXX@PLT
            mov %eax, 0x62000e20
            cmp $0x80020023, %eax
            jne fail
            mov $0x62000e00, %edi
            .org 0xb20, 0x90
            call ThreadDestroyXX@PLT
            test %eax, %eax
            jne fail
            cmpq $0, 0x62000e00
            jne fail
            mov $0x62000e80, %edi
            xor %esi, %esi
            mov $112, %edx
            .org 0xb50, 0x90
            call FillServiceXXXX@PLT
            cmp $0x62000e80, %rax
            jne fail
            mov %rax, %rdi
            mov $0x62000d80, %esi
            mov $112, %edx
            .org 0xb80, 0x90
            call CopyServiceXXXX@PLT
            cmp $0x62000e80, %rax
            jne fail
            cmpb $112, 111(%rax)
            jne fail
            mov $0x62000f00, %edi
            xor %esi, %esi
            mov $32, %edx
            .org 0xbb0, 0x90
            call FillServiceXXXX@PLT
            cmp $0x62000f00, %rax
            jne fail
            mov $0x62000f40, %edi
            mov $0x62000f80, %esi
            mov $32, %edx
            .org 0xbe0, 0x90
            call StringCopyXXXXX@PLT
            cmp $7, %rax
            jne fail
            cmpl $0x74786966, 0x62000f40
            jne fail
            cmpl $0x00657275, 0x62000f44
            jne fail
            mov $160, %edi
            .org 0xc20, 0x90
            call SysmoduleLoadXX@PLT
            test %eax, %eax
            jne fail
            mov $0x62000fa0, %edi
            .org 0xc40, 0x90
            call InitialUserXXXX@PLT
            test %eax, %eax
            jne fail
            cmpl $1, 0x62000fa0
            jne fail
            xor %edi, %edi
            .org 0xc70, 0x90
            call SaveDataInitXXX@PLT
            test %eax, %eax
            jne fail
            .org 0xc90, 0x90
            call CommonInitXXXXX@PLT
            test %eax, %eax
            jne fail
            .org 0xcb0, 0x90
            call SaveDialogInitX@PLT
            test %eax, %eax
            jne fail
            mov $0x62001100, %edi
            xor %esi, %esi
            mov $80, %edx
            .org 0xcd0, 0x90
            call FillServiceXXXX@PLT
            cmp $0x62001100, %rax
            jne fail
            mov 0x62000fa0, %ecx
            mov %ecx, (%rax)
            movq $0x62000f40, 8(%rax)
            movl $48, 16(%rax)
            movl $1, 32(%rax)
            movl $-1, 40(%rax)
            mov %rax, %rdi
            mov $0x62001200, %esi
            .org 0xd40, 0x90
            call SaveMountXXXXXX@PLT
            cmp $0x809f0008, %eax
            jne fail
            mov $0x62001300, %edi
            mov $64, %esi
            mov $0x62001280, %edx
            mov $0x62001200, %ecx
            mov $0x62000f40, %r8d
            xor %eax, %eax
            .org 0xd80, 0x90
            call PathFormatXXXXX@PLT
            cmp $8, %eax
            jne fail
            mov $0x62001300, %edi
            mov $0x62001400, %esi
            .org 0xdb0, 0x90
            call SaveStatXXXXXXX@PLT
            cmp $0x80020002, %eax
            jne fail
            xor %edi, %edi
            mov $0x62001200, %esi
            .org 0xde0, 0x90
            call SaveUnmountXXXX@PLT
            cmp $0x809f0004, %eax
            jne fail
            mov $261, %edi
            .org 0xe10, 0x90
            call SysmoduleLoadXX@PLT
            test %eax, %eax
            jne fail
            mov $0x62001500, %edi
            xor %esi, %esi
            mov $16, %edx
            .org 0xe30, 0x90
            call FillServiceXXXX@PLT
            cmp $0x62001500, %rax
            jne fail
            movl $16, (%rax)
            movl $16384, 8(%rax)
            mov %rax, %rdi
            .org 0xe60, 0x90
            call UdsInitializeXX@PLT
            test %eax, %eax
            jne fail
            mov $0x62001520, %edi
            .org 0xe80, 0x90
            call InitialUserXXXX@PLT
            test %eax, %eax
            jne fail
            mov $0x62001530, %edi
            mov 0x62001520, %esi
            xor %edx, %edx
            xor %ecx, %ecx
            .org 0xeb0, 0x90
            call UdsContextXXXXX@PLT
            test %eax, %eax
            jne fail
            mov $0x62001540, %edi
            .org 0xed0, 0x90
            call UdsHandleXXXXXX@PLT
            test %eax, %eax
            jne fail
            mov 0x62001530, %edi
            mov 0x62001540, %esi
            xor %edx, %edx
            .org 0xf00, 0x90
            call UdsRegisterXXXX@PLT
            test %eax, %eax
            jne fail
            mov $0x62001560, %edi
            xor %esi, %esi
            mov $128, %edx
            .org 0xf20, 0x90
            call FillServiceXXXX@PLT
            cmp $0x62001560, %rax
            jne fail
            mov $0x62001600, %edi
            xor %esi, %esi
            mov $128, %edx
            .org 0xf50, 0x90
            call FillServiceXXXX@PLT
            cmp $0x62001600, %rax
            jne fail
            mov $0x63000000, %edi
            mov $0x4c40, %esi
            mov $18, %edx
            .org 0xf80, 0x90
            call ProtectDataXXXX@PLT
            test %eax, %eax
            jne fail
            movb $0x31, 0x63007fff
            mov $0x63010000, %edi
            mov $0x69b0, %esi
            mov $17, %edx
            .org 0xfb0, 0x90
            call ProtectDataXXXX@PLT
            test %eax, %eax
            jne fail
            cmpb $0x52, 0x63017fff
            jne fail
            mov $0x62001700, %edi
            mov $13, %esi
            .org 0xfe0, 0x90
            call AgcInitXXXXXXXX@PLT
            test %eax, %eax
            jne fail
            mov $13, %edi
            .org 0xff8, 0x90
            call AgcNextXXXXXXXX@PLT
            cmp $0x51000000, %rax
            jne fail
            cmpl $137, 56(%rax)
            jne fail
            mov 48(%rax), %rcx
            cmpl $0xe24f806d, (%rcx)
            jne fail
            mov $13, %edi
            .org 0x1040, 0x90
            call AgcInternalXXXX@PLT
            cmp $0x51200000, %rax
            jne fail
            cmpl $24, 56(%rax)
            jne fail
            mov 48(%rax), %rcx
            cmpl $0x6ac156ef, 96(%rcx)
            jne fail
            mov $0x62001740, %edi
            .org 0x1080, 0x90
            call AgcTrinityXXXXX@PLT
            test %eax, %eax
            jne fail
            cmpb $0, 0x62001740
            jne fail
            mov $0x62001760, %edi
            mov $128, %esi
            mov $64, %edx
            .org 0x10b0, 0x90
            call registration_tail
            cmp $0x8a6c9018, %eax
            je registration_result
            ud2
            .org 0x10d0, 0x90
        registration_tail:
            jmp RegistrationXXX@PLT
        registration_result:
            cmpq $0, 0x62001760
            jne fail
            mov $4194304, %edi
            mov $65536, %esi
            mov $12, %edx
            mov $0x62001780, %ecx
            .org 0x1110, 0x90
            call KernelDirectXXX@PLT
            test %eax, %eax
            jne fail
            cmpq $0, 0x62001780
            jne fail
            mov $0x620017c0, %edi
            mov $32, %esi
            mov $0x620017a0, %edx
            xor %ecx, %ecx
            mov $4096, %r8d
            xor %eax, %eax
            .org 0x1150, 0x90
            call DirectLabelXXXX@PLT
            cmp $15, %eax
            jne fail
            mov $0x620017f0, %edi
            mov $4194304, %esi
            mov $50, %edx
            xor %ecx, %ecx
            mov 0x62001780, %r8
            mov $65536, %r9d
            movq $0x620017c0, (%rsp)
            .org 0x1190, 0x90
            call DirectMapXXXXXX@PLT
            test %eax, %eax
            jne fail
            mov 0x620017f0, %rcx
            cmp $0x52000000, %rcx
            jne fail
            movb $0x41, (%rcx)
            movb $0x52, 4194303(%rcx)
            mov $0x62001800, %edi
            xor %esi, %esi
            mov $96, %edx
            .org 0x11e0, 0x90
            call FillServiceXXXX@PLT
            mov $0x62001800, %edi
            mov $0x62001900, %esi
            mov $96, %edx
            .org 0x1200, 0x90
            call CopyServiceXXXX@PLT
            mov $0x62001880, %edi
            xor %esi, %esi
            mov $96, %edx
            .org 0x1220, 0x90
            call FillServiceXXXX@PLT
            mov $0x62001880, %edi
            mov $0x62001980, %esi
            mov $96, %edx
            .org 0x1240, 0x90
            call CopyServiceXXXX@PLT
            mov $0x62001a00, %edi
            .org 0x1260, 0x90
            call driver_tail
            cmp $0x8a6c9018, %eax
            jne fail
            jmp owner_result
            .org 0x1280, 0x90
        driver_tail:
            jmp DriverQueryXXXX@PLT
        owner_result:
            cmpl $0xa5a5a5a5, 0x62001a00
            jne fail
            mov $0x62001a20, %edi
            .org 0x12b0, 0x90
            call length_tail
            cmp $0x8a6c9018, %eax
            jne fail
            jmp length_result
            .org 0x12d0, 0x90
        length_tail:
            jmp DriverLengthXXX@PLT
        length_result:
            cmpl $0xa5a5a5a5, 0x62001a20
            jne fail
            mov $65536, %edi
            mov $65536, %esi
            mov $12, %edx
            mov $0x62001a40, %ecx
            .org 0x1310, 0x90
            call KernelDirectXXX@PLT
            test %eax, %eax
            jne fail
            cmpq $4194304, 0x62001a40
            jne fail
            mov $0x62001a60, %edi
            mov $32, %esi
            mov $0x620017a0, %edx
            mov $1, %ecx
            mov $64, %r8d
            xor %eax, %eax
            .org 0x1350, 0x90
            call DirectLabelXXXX@PLT
            cmp $13, %eax
            jne fail
            mov $0x62001a90, %edi
            mov $65536, %esi
            mov $50, %edx
            xor %ecx, %ecx
            mov 0x62001a40, %r8
            mov $65536, %r9d
            movq $0x62001a60, (%rsp)
            .org 0x1390, 0x90
            call DirectMapXXXXXX@PLT
            test %eax, %eax
            jne fail
            mov 0x62001a90, %rcx
            cmp $0x52400000, %rcx
            jne fail
            movb $0x63, (%rcx)
            movb $0x74, 65535(%rcx)
            mov $0x62001aa0, %edi
            .org 0x13e0, 0x90
            call driver_tail
            cmp $0x8a6c9018, %eax
            jne fail
            cmpl $0xa5a5a5a5, 0x62001aa0
            jne fail
            mov $0x62001ab0, %edi
            .org 0x1410, 0x90
            call length_tail
            cmp $0x8a6c9018, %eax
            jne fail
            cmpl $0xa5a5a5a5, 0x62001ab0
            jne fail
            mov $0x62001ac0, %edi
            xor %esi, %esi
            mov $848, %edx
            .org 0x1450, 0x90
            call FillServiceXXXX@PLT
            cmp $0x62001ac0, %rax
            jne fail
            cmpb $0, (%rax)
            jne fail
            cmpb $0, 847(%rax)
            jne fail
            movb $0x31, (%rax)
            movb $0x42, 847(%rax)
            mov %rax, %rdi
            xor %esi, %esi
            mov $848, %edx
            .org 0x14a0, 0x90
            call FillServiceXXXX@PLT
            cmp $0x62001ac0, %rax
            jne fail
            sub $0x800, %rsp
            lea 16(%rsp), %rdi
            xor %esi, %esi
            mov $848, %edx
            .org 0x14d0, 0x90
            call FillServiceXXXX@PLT
            cmp $0x7ffef7a0, %rax
            jne fail
            cmpb $1, 0x62001e20
            je video_setup
            ja invalid_service_case
            mov $33423360, %edi
            mov $65536, %esi
            mov $12, %edx
            mov $0x62001e30, %ecx
            .org 0x1510, 0x90
            call KernelDirectXXX@PLT
            test %eax, %eax
            jne fail
            cmpq $0x410000, 0x62001e30
            jne fail
            mov $0x62001e50, %edi
            mov $32, %esi
            mov $0x620017a0, %edx
            mov $2, %ecx
            mov $32640, %r8d
            xor %eax, %eax
            .org 0x1550, 0x90
            call DirectLabelXXXX@PLT
            cmp $16, %eax
            jne fail
            mov $0x62001e80, %edi
            mov $33423360, %esi
            mov $50, %edx
            xor %ecx, %ecx
            mov 0x62001e30, %r8
            mov $65536, %r9d
            movq $0x62001e50, (%rsp)
            .org 0x1590, 0x90
            call DirectMapXXXXXX@PLT
            test %eax, %eax
            jne fail
            mov 0x62001e80, %rcx
            cmp $0x52410000, %rcx
            jne fail
            movb $0x85, (%rcx)
            movb $0x96, 33423359(%rcx)
            mov $0x62001e90, %edi
            .org 0x15e0, 0x90
            call driver_tail
            cmp $0x8a6c9018, %eax
            jne fail
            mov $0x62001ea0, %edi
            .org 0x1600, 0x90
            call length_tail
            cmp $0x8a6c9018, %eax
            jne fail
            mov $33423360, %edi
            mov $65536, %esi
            mov $12, %edx
            mov $0x62001ec0, %ecx
            .org 0x1630, 0x90
            call KernelDirectXXX@PLT
            test %eax, %eax
            jne fail
            cmpq $0x23f0000, 0x62001ec0
            jne fail
            mov $0x62001ee0, %edi
            mov $32, %esi
            mov $0x620017a0, %edx
            mov $3, %ecx
            mov $32640, %r8d
            xor %eax, %eax
            .org 0x1670, 0x90
            call DirectLabelXXXX@PLT
            cmp $16, %eax
            jne fail
            mov $0x62001f10, %edi
            mov $33423360, %esi
            mov $50, %edx
            xor %ecx, %ecx
            mov 0x62001ec0, %r8
            mov $65536, %r9d
            movq $0x62001ee0, (%rsp)
            .org 0x16b0, 0x90
            call DirectMapXXXXXX@PLT
            test %eax, %eax
            jne fail
            mov 0x62001f10, %rcx
            cmp $0x543f0000, %rcx
            jne fail
            movb $0xa7, (%rcx)
            movb $0xb8, 33423359(%rcx)
            mov $0x62001f20, %edi
            .org 0x16f0, 0x90
            call driver_tail
            cmp $0x8a6c9018, %eax
            jne fail
            mov $0x62001f30, %edi
            .org 0x1710, 0x90
            call length_tail
            cmp $0x8a6c9018, %eax
            jne fail
        video_setup:
            add $0x7f0, %rsp
            mov $0x62001f60, %edi
            movabs $0x8000000022000000, %rsi
            xor %edx, %edx
            mov $3840, %ecx
            mov $2160, %r8d
            xor %r9d, %r9d
            movq $0, (%rsp)
            movq $0, 8(%rsp)
            movabs $0x13579bdf2468ace0, %rax
            .org 0x1770, 0x90
            call VideoAttrXXXXXX@PLT
            movabs $0x13579bdf2468ace0, %rcx
            cmp %rcx, %rax
            jne fail
            mov $0x62001fb8, %edi
            xor %esi, %esi
            mov $64, %edx
            .org 0x17a0, 0x90
            call FillServiceXXXX@PLT
            cmp $0x62001fb8, %rax
            jne fail
            cmpq $0, (%rax)
            jne fail
            cmpq $0, 32(%rax)
            jne fail
            mov 0x62001e80, %rdi
            mov %rdi, (%rax)
            mov 0x62001f10, %rdi
            mov %rdi, 32(%rax)
            mov $1, %edi
            xor %esi, %esi
            xor %edx, %edx
            mov %rax, %rcx
            mov $2, %r8d
            cmpb $1, 0x62001e20
            jne video_group
            inc %r8d
        video_group:
            mov $0x62001f60, %r9d
            movq $0, (%rsp)
            movq $0, 8(%rsp)
            .org 0x1820, 0x90
            call VideoBuffersXXX@PLT
            test %rax, %rax
            jne fail
            cmp $1, %rdi
            jne fail
            test %rsi, %rsi
            jne fail
            test %rdx, %rdx
            jne fail
            cmp $0x62001fb8, %rcx
            jne fail
            cmp $2, %r8
            jne fail
            cmp $0x62001f60, %r9
            jne fail
            mov (%rsp), %rdi
            or 8(%rsp), %rdi
            jne fail
            mov $2490368, %edi
            mov $65536, %esi
            mov $12, %edx
            mov %rsp, %rcx
            .org 0x1890, 0x90
            call KernelDirectXXX@PLT
            test %eax, %eax
            jne fail
            cmpq $0x43d0000, (%rsp)
            jne fail
            mov $0x62002010, %edi
            mov $32, %esi
            mov $0x620017a0, %edx
            mov $4, %ecx
            mov $2432, %r8d
            xor %eax, %eax
            .org 0x18d0, 0x90
            call DirectLabelXXXX@PLT
            cmp $15, %eax
            jne fail
            mov $0x62002040, %edi
            mov $2490368, %esi
            mov $50, %edx
            xor %ecx, %ecx
            mov (%rsp), %r8
            mov $65536, %r9d
            movq $0x62002010, (%rsp)
            .org 0x1910, 0x90
            call DirectMapXXXXXX@PLT
            test %eax, %eax
            jne fail
            mov 0x62002040, %rcx
            cmp $0x563d0000, %rcx
            jne fail
            movb $0xc9, (%rcx)
            movb $0xda, 2490367(%rcx)
            mov $0x62002060, %edi
            xor %esi, %esi
            mov $40, %edx
            .org 0x1950, 0x90
            call FillServiceXXXX@PLT
            mov $0x620020a0, %edi
            xor %esi, %esi
            mov $40, %edx
            .org 0x1970, 0x90
            call FillServiceXXXX@PLT
            mov $0x620020e0, %edi
            .org 0x1990, 0x90
            call driver_tail
            cmp $0x8a6c9018, %eax
            jne fail
            mov $0x620020f0, %edi
            .org 0x19b0, 0x90
            call length_tail
            cmp $0x8a6c9018, %eax
            jne fail
            mov $0x62002100, %edi
            .org 0x19d0, 0x90
            call driver_tail
            cmp $0x8a6c9018, %eax
            jne fail
            mov $0x62002110, %edi
            .org 0x19f0, 0x90
            call length_tail
            cmp $0x8a6c9018, %eax
            jne fail
            mov $0x62002300, %edi
            mov $0x62002200, %esi
            mov $192, %edx
            .org 0x1a20, 0x90
            call CopyServiceXXXX@PLT
            cmp $0x62002300, %rax
            jne fail
            mov $65536, %edi
            mov $65536, %esi
            mov $12, %edx
            mov %rsp, %rcx
            .org 0x1a50, 0x90
            call KernelDirectXXX@PLT
            test %eax, %eax
            jne fail
            cmpq $0x4630000, (%rsp)
            jne fail
            mov $0x62002140, %edi
            mov $32, %esi
            mov $0x620017a0, %edx
            mov $5, %ecx
            mov $64, %r8d
            xor %eax, %eax
            .org 0x1a90, 0x90
            call DirectLabelXXXX@PLT
            cmp $13, %eax
            jne fail
            mov $0x62002170, %edi
            mov $65536, %esi
            mov $50, %edx
            xor %ecx, %ecx
            mov (%rsp), %r8
            mov $65536, %r9d
            movq $0x62002140, (%rsp)
            .org 0x1ad0, 0x90
            call DirectMapXXXXXX@PLT
            test %eax, %eax
            jne fail
            cmpq $0x56630000, 0x62002170
            jne fail
            mov $0x62002410, %edi
            xor %esi, %esi
            mov $40, %edx
            .org 0x1b00, 0x90
            call FillServiceXXXX@PLT
            mov $0x62002450, %edi
            xor %esi, %esi
            mov $40, %edx
            .org 0x1b20, 0x90
            call FillServiceXXXX@PLT
            mov $0x62002490, %edi
            .org 0x1b40, 0x90
            call driver_tail
            cmp $0x8a6c9018, %eax
            jne fail
            mov $0x620024a0, %edi
            .org 0x1b60, 0x90
            call length_tail
            cmp $0x8a6c9018, %eax
            jne fail
            mov $0x620024b0, %edi
            .org 0x1b80, 0x90
            call driver_tail
            cmp $0x8a6c9018, %eax
            jne fail
            mov $0x620024c0, %edi
            .org 0x1ba0, 0x90
            call length_tail
            cmp $0x8a6c9018, %eax
            jne fail
            mov 0x62002170, %rdi
            mov $0x62002300, %esi
            mov $192, %edx
            .org 0x1bd0, 0x90
            call CopyServiceXXXX@PLT
            lea 256(%rax), %rdi
            mov $0x62002200, %esi
            mov $48, %edx
            .org 0x1bf0, 0x90
            call CopyServiceXXXX@PLT
            cmp $0x56630100, %rax
            jne fail
            mov $0x62002500, %edi
            mov $0x62002504, %esi
            .org 0x1c10, 0x90
            call CompareXXXXXXXX@PLT
            test %eax, %eax
            jge fail
            mov $0x62002504, %edi
            mov $0x62002500, %esi
            .org 0x1c30, 0x90
            call CompareXXXXXXXX@PLT
            test %eax, %eax
            jle fail
            mov $0x62002500, %edi
            mov $0x62002508, %esi
            .org 0x1c50, 0x90
            call CompareXXXXXXXX@PLT
            test %eax, %eax
            jne fail
            {shader_mapping(0x1c70, 6, 0x62002540, 0x62002570, 0x62002600, 376)}
            {shader_mapping(0x1d50, 7, 0x62002590, 0x620025c0, 0x62002800, 800)}
        shader_arguments:
            mov $0x620025e0, %edi
            mov 0x62002570, %rsi
            mov 0x620025c0, %rdx
            .org 0x1e30, 0x90
            call shader_thunk
            test %eax, %eax
            jne fail
            jmp shader_created
            .org 0x1e50, 0x90
        shader_thunk:
            mov $0x8a6c000a, %eax
            test %rdi, %rdi
            jz shader_invalid
            test %rsi, %rsi
            jz shader_invalid
            test %rdx, %rdx
            jz shader_invalid
            mov $0x8a6c0002, %eax
            test %dl, %dl
            je ShaderCreateXXX@PLT
        shader_invalid:
            ret
        invalid_service_case:
            add $0x7f0, %rsp
            cmpb $3, 0x62001e20
            je status_arguments
            ja invalid_late_case
            jmp shader_arguments
        shader_created:
            cmpq $0x56640000, 0x620025e0
            jne fail
            mov $0x620025f0, %edi
            .org 0x1eb0, 0x90
            call driver_tail
            cmp $0x8a6c9018, %eax
            jne fail
            mov $0x62002b40, %edi
            .org 0x1ed0, 0x90
            call length_tail
            cmp $0x8a6c9018, %eax
            jne fail
            mov $0x62002b60, %edi
            xor %esi, %esi
            mov $64, %edx
            .org 0x1ef0, 0x90
            call FillServiceXXXX@PLT
            cmp $0x62002b60, %rax
            jne fail
            mov $65536, %edi
            mov $65536, %esi
            mov $12, %edx
            mov %rsp, %rcx
            .org 0x1f20, 0x90
            call KernelDirectXXX@PLT
            test %eax, %eax
            jne fail
            cmpq $0x4660000, (%rsp)
            jne fail
            mov $0x62002bc0, %edi
            mov $32, %esi
            mov $0x620017a0, %edx
            mov $8, %ecx
            mov $64, %r8d
            xor %eax, %eax
            .org 0x1f60, 0x90
            call DirectLabelXXXX@PLT
            cmp $13, %eax
            jne fail
            mov $0x62002bf0, %edi
            mov $65536, %esi
            mov $50, %edx
            xor %ecx, %ecx
            mov (%rsp), %r8
            mov $65536, %r9d
            movq $0x62002bc0, (%rsp)
            .org 0x1fa0, 0x90
            call DirectMapXXXXXX@PLT
            test %eax, %eax
            jne fail
            cmpq $0x56660000, 0x62002bf0
            jne fail
            mov $0x62002c10, %edi
            xor %esi, %esi
            mov $8, %edx
            .org 0x1fd0, 0x90
            call FillServiceXXXX@PLT
            mov $0x62002c40, %edi
            xor %esi, %esi
            mov $264, %edx
            .org 0x1ff0, 0x90
            call FillServiceXXXX@PLT
            cmp $0x62002c40, %rax
            jne fail
            cmpb $0, (%rax)
            jne fail
            cmpb $0, 263(%rax)
            jne fail
            movb $0x31, (%rax)
            movb $0x75, 263(%rax)
            mov 0x62002bf0, %rdi
            mov %rax, %rsi
            mov $264, %edx
            .org 0x2040, 0x90
            call CopyServiceXXXX@PLT
            lea 512(%rax), %rdi
            mov $0x62002b60, %esi
            movb $0x61, 39(%rsi)
            mov $40, %edx
            .org 0x2060, 0x90
            call CopyServiceXXXX@PLT
            cmp $0x56660200, %rax
            jne fail
            .org 0x2080, 0x90
            call CounterFreqXXXX@PLT
            cmp $1596300209, %rax
            jne fail
        status_arguments:
            mov $0x62002d80, %edi
            .org 0x20a0, 0x90
            call SystemStatusXXX@PLT
            test %eax, %eax
            jne fail
            mov $0x62002e20, %edi
            mov $255, %esi
            cmpb $3, 0x62001e20
            jne fill_status
            dec %esi
        fill_status:
            mov $64, %edx
            .org 0x20e0, 0x90
            call FillServiceXXXX@PLT
            cmp $0x62002e20, %rax
            jne fail
        callback_begin:
            call allocate_callback
            mov $16, %edi
            .org 0x2100, 0x90
            call OperatorNewXXXX@PLT
            cmp $0x5047c9f0, %rax
            jne fail
            mov %rax, 0x62002e70
            movb $0x29, 15(%rax)
        thread_construct_args:
            mov $0x62002e80, %edi
            .org 0x2130, 0x90
            call PadConstructXXX@PLT
            mov $0x62002e80, %edi
            movabs $0xa5a5a5a5a5a5a5a5, %rcx
            cmp (%rdi), %rcx
            jne fail
            cmpq $0, 8(%rdi)
            je fail
            cmpq $0, 16(%rdi)
            je fail
            cmpb $0, 24(%rdi)
            jne fail
            lea thread_vtable(%rip), %rcx
            mov %rcx, (%rdi)
            call select_thread_output
            .org 0x2180, 0x90
            call PadLaunchXXXXXX@PLT
            call select_thread_output
            movb $1, 16(%rsi)
            mov $0x62002e80, %edi
            cmpb $1, 24(%rdi)
            jne fail
            .org 0x21b0, 0x90
            call PadDestroyXXXXX@PLT
            mov $0x62002e80, %edi
            cmpq $0, 8(%rdi)
            jne fail
            cmpq $0, 16(%rdi)
            jne fail
            cmpq $0x68000000, 64(%rdi)
            jne fail
            jmp after_destroy
        next_allocation:
            mov $16, %edi
            .org 0x21f0, 0x90
            call OperatorNewXXXX@PLT
            .org 0x2200, 0x90
            call HideSplashXXXXX@PLT
        .endif
        .endif
        .endif
            ud2
        .else
            add $8, %rsp
            ret
        .endif
        .else
            incl marker(%rip)
            ret
        fail:
            ud2
        .endif
        .if {int(pad)}
            .type EagerMallocXXXX,@function
            .org 0x2800, 0x90
        allocate_callback:
            push %rbp
            mov %rsp, %rbp
            sub $16, %rsp
            mov %rax, -16(%rbp)
            lea callback_table(%rip), %rdx
            mov %rdx, callback_global(%rip)
            mov EagerMallocXXXX@GOTPCREL(%rip), %rax
            mov %rax, 648(%rdx)
            mov $4634048, %edi
            mov %rdi, -8(%rbp)
            .org 0x2840, 0x90
            mov callback_global(%rip), %rax
            mov 648(%rax), %rax
            mov -8(%rbp), %rdi
            call *%rax
            mov %rax, callback_result(%rip)
            cmp $0x50011430, %rax
            jne fail
            movb $0x53, (%rax)
            movb $0x72, 2317024(%rax)
            movb $0x97, 4634047(%rax)
            mov %rax, %rdi
            xor %esi, %esi
            mov -8(%rbp), %rdx
            .org 0x28a0, 0x90
            call FillServiceXXXX@PLT
            cmp callback_result(%rip), %rax
            jne fail
            mov -16(%rbp), %rax
            leave
            ret
            .org 0x2900, 0x90
        thread_vtable:
            .quad 0x804920
            .org 0x2920, 0x90
        child_entry:
            push %rsp
            call select_thread_output
            mov %fs:0, %rax
            mov %rax, 24(%rsi)
            call prepare_payload
            .org 0x2940, 0x90
            call PadReleaseXXXXX@PLT
            movb $1, 17(%rsi)
            jmp joined_worker
            .org 0x2950, 0x90
        select_thread_output:
            mov $0x62002ec0, %esi
            cmpb $1, 16(%rsi)
            jne selected_thread_output
            add $40, %esi
        selected_thread_output:
            ret
        after_destroy:
            cmpb $0, 0x62002f78
            jne join_first
            cmpb $1, 0x62002ef8
            je recycle_allocation
            movabs $0xa5a5a5a5a5a5a5a5, %rax
            mov %rax, (%rdi)
            jmp thread_construct_args
        invalid_late_case:
            cmpb $5, 0x62001e20
            je thread_construct_args
            ja fill_run_start
            jmp callback_begin
        recycle_allocation:
            mov $16, %edi
            .org 0x29c0, 0x90
            call MallocServiceXX@PLT
            cmp $0x5047ca00, %rax
            jne fail
            mov %rax, %rdi
            movabs $0x8a76543210fedcba, %rax
            .org 0x29f0, 0x90
            call FreeServiceXXXX@PLT
            movabs $0x8a76543210fedcba, %rcx
            cmp %rcx, %rax
            jne fail
            mov $16, %edi
            .org 0x2a20, 0x90
            call MallocServiceXX@PLT
            cmp $0x5047ca00, %rax
            jne fail
            movb $0x37, (%rax)
            movb $0x59, 15(%rax)
            xor %edi, %edi
            mov $112888, %esi
            .org 0x2a50, 0x90
            call ReallocServiceX@PLT
            cmp $0x5047ca10, %rax
            jne fail
            movb $0x62, (%rax)
            movb $0x94, 112887(%rax)
        fill_run_start:
            mov $1, %r12d
            mov $0x62002f40, %r13d
            mov $3, %r14d
        fill_run_args:
            mov %r13, %rdi
            mov %r12d, %esi
            mov %r14d, %edx
            .org 0x2ab0, 0x90
            call FillServiceXXXX@PLT
            cmp %r13, %rax
            jne fail
            inc %r12d
            cmp $3, %r12d
            ja next_allocation
            je fill_run_last
            mov $0x62002f48, %r13d
            mov $4, %r14d
            cmpb $6, 0x62001e20
            jne fill_run_args
            mov $0x62002f5d, %r13d
            jmp fill_run_args
        fill_run_last:
            mov $0x62002f5a, %r13d
            mov $6, %r14d
            jmp fill_run_args
            .org 0x2b00, 0x90
        join_first:
            mov 0x62002ec0, %rdi
            xor %esi, %esi
            mov $99, %eax
            .org 0x2b10, 0x90
            call WorkerJoinXXXXX@PLT
            add $24, %rsp
            ret
        joined_worker:
            call WorkerSelfXXXXX@PLT
            cmp %fs:0, %rax
            jne fail
            .org 0x2b40, 0x90
            mov $0, %edi
            call FreeServiceXXXX@PLT
            mov %rsp, %rdi
            mov $255, %esi
            mov $8, %edx
            call FillServiceXXXX@PLT
            cmpb $1, 0x62002f78
            jne worker_return
            sub $64, %rsp
            lea 32(%rsp), %rbp
            mov -24(%rbp), %rdi
            .org 0x2b80, 0x90
            call OperatorDeleteX@PLT
            add $64, %rsp
        worker_return:
            add $8, %rsp
            xor %eax, %eax
            ret
        prepare_payload:
            cmpb $0, 0x62002f78
            je no_payload
            mov 0x62002e70, %rax
            movl $0, (%rax)
            movq $0x804920, 8(%rax)
            mov %rax, -48(%rsp)
        no_payload:
            ret
        .endif
        .data
        marker: .long 0
        .if {int(pad)}
            .p2align 3
        callback_global: .quad 0
        callback_table: .zero 656
        callback_result: .quad 0
        .endif
    """, "-pie", f"-Ttext={return_probe or 0x2000:#x}", "-init", "begin", "-z", "lazy",
             "--unresolved-symbols=ignore-all", *flags)
    path = root / "eboot.bin"
    data = bytearray(path.read_bytes())
    struct.pack_into("<H", data, 7, 0x209)
    struct.pack_into("<H", data, 16, 0xfe10)
    path.write_bytes(native_imports(data, intent, video, user, pad) if libc or return_probe else data)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as scratch:
        llvm = Path(sys.argv[2]).resolve()
        stubs = stub_libraries(llvm)

        def run(*args, **options):
            # Never use a previous sample's files as linker inputs.
            with tempfile.TemporaryDirectory(dir=scratch) as sample:
                root = Path(sample)
                make_native(root, llvm, stubs=stubs, **options)
                return subprocess.call([sys.argv[1], root / "eboot.bin", *args])

        libc = sys.argv[3:] == ["--libc"]
        status = run(libc=libc)
        for text in (0x2000, 0x5000, 0x9000):
            if status == 0 and not libc:
                status = run(hex(text), return_probe=text)
        if status == 0 and libc:
            status = run("--constructors", libc=True, constructors=True)
        if status == 0 and libc:
            status = run("--intent", libc=True, constructors=True, intent=True)
        if status == 0 and libc:
            status = run("--video", libc=True, constructors=True, intent=True, video=True)
        if status == 0 and libc:
            status = run("--user", libc=True, constructors=True, intent=True, video=True, user=True)
        if status == 0 and libc:
            status = run("--pad", libc=True, constructors=True, intent=True, video=True, user=True, pad=True)
        sys.exit(status)
