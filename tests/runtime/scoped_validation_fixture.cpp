#include "scoped_entry_fixture.hpp"
#include <algorithm>
#include <array>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string_view>

namespace {
using scoped_fixture::Elf;

// Use the same CRT shape as scoped_entry.cpp but leave the native import
// resolution, loader checks and provider traps to the real command line.
Elf app(uint32_t iterations, std::string_view mode) {
    constexpr uint64_t entry = 0x1100, init = 0x1200;
    Elf elf(0xfe10);
    elf.put(24, entry);
    elf.segment(1, 5, 0x1000, 4096, 4096);
    elf.segment(1, 6, 0x4000, 4096, 4096);
    elf.segment(1, 4, 0x7000, 0x4000, 0x4000);

    uint32_t name = 1;
    auto text = [&](std::string s) {
        const auto offset = name;
        std::memcpy(elf.bytes.data() + 0x7000 + name, s.c_str(), s.size() + 1);
        name += s.size() + 1;
        return offset;
    };
    // Each undefined function has a lazy JUMP_SLOT and RIP-relative PLT stub.
    auto import = [&](uint64_t index, std::string nid, bool kernel = false) {
        const auto sym = 0x7400 + index * 24;
        elf.put(sym, text(nid + (kernel ? "#C#B" : "#D#A")));
        elf.bytes[sym + 4] = 0x12;
        const auto slot = 0x4000 + (index - 1) * 8;
        const auto rela = 0x9000 + (index - 1) * 24;
        elf.put(rela, slot);
        elf.put(rela + 8, (index << 32) | 7);
        const auto stub = 0x1300 + (index - 1) * 16;
        elf.put(stub, uint16_t{0x25ff});
        elf.put(stub + 2, int32_t(slot - stub - 6));
        return stub;
    };
    // Vary both relocation order and the CRT call site for the session test.
    const bool indirect = mode == "indirect";
    const auto env = import(indirect ? 2 : 1, "bzQExy189ZI");
    const auto on_exit = import(indirect ? 1 : 2, "8G2LB+A3rzg");
    const auto missing = import(3, "BBBBBBBBBBB");
    const auto create = import(4, "6UgtwV+0zb4", true);
    const bool archive = mode == "archive";
    const bool recycle = mode == "recycle";
    const auto join = recycle ? import(5, "onNY9Byn-W8", true) : 0;
    const bool clock = mode == "clock";
    const auto tsc = clock ? import(5, "-2IRUCO--PM", true) : 0;
    const auto sleep = clock ? import(6, "1jfXLRVzisc", true) : 0;
    const auto slots = archive || clock ? 6u : recycle ? 5u : 4u;
    const auto open_file = archive ? import(5, "1G3lF1Gg1k8", true) : 0;
    const auto pread_file = archive ? import(6, "+r3rMFwItV4", true) : 0;
    elf.put(0x7800, 1u);
    elf.put(0x7804, slots + 1);
    const auto libc = text("libc");
    const auto kernel = text("libkernel");
    const uint64_t tags[]{
        1, text("libc.prx"), 0x61000045, (257ull << 32) + libc, 0x61000049, (0x30001ull << 32) + libc,
        1, text("libkernel.prx"), 0x61000045, (0x10101ull << 32) + kernel, 0x61000049, (0x20001ull << 32) + kernel,
        12, init, 5, 0x7000, 10, name, 6, 0x7400, 11, 24, 4, 0x7800,
        23, 0x9000, 2, slots * 24, 20, 7, 0, 0
    };
    std::memcpy(elf.bytes.data() + 0x8000, tags, sizeof(tags));
    elf.segment(2, 0, 0x8000, sizeof(tags), sizeof(tags));

    auto pc = entry;
    auto emit = [&](std::initializer_list<uint8_t> code) {
        std::copy(code.begin(), code.end(), elf.bytes.begin() + pc);
        pc += code.size();
    };
    auto displacement = [&](uint64_t target) {
        elf.put(pc, int32_t(target) - int32_t(pc + 4));
        pc += 4;
    };
    auto call = [&](uint64_t target) { emit({0xe8}); displacement(target); };
    emit({0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x50,
          0x44, 0x8b, 0x37, 0x48, 0x89, 0xf3, 0x4c, 0x8d, 0x7f, 8});
    if (indirect) {
        emit({0xff, 0x15});
        displacement(0x4008);
    } else call(env);
    emit({0x48, 0x89, 0xdf});
    call(on_exit);
    emit({0x48, 0x8d, 0x3d});
    displacement(init);
    call(on_exit);
    call(init);
    elf.bytes[init] = 0xc3;

    if (clock) {
        // Expose both TSC samples to validation through the final import.
        call(tsc);
        emit({0x49, 0x89, 0xc4, 0xbf}); // mov r12,rax; mov edi,microseconds
        elf.put(pc, iterations);
        pc += 4;
        call(sleep);
        call(tsc);
        emit({0x4c, 0x89, 0xe7, 0x48, 0x89, 0xc6}); // mov rdi,r12; mov rsi,rax
        call(missing);
        return elf;
    }
    if (recycle) {
        // Repeatedly create a joinable worker and verify its return value
        // inside the guest before issuing the next request. The child uses
        // the launcher-provided stack, callback trap and fresh RDI.
        constexpr uint64_t worker = 0x1500, fail = 0x1510, handle = 0x4200, result = 0x4210;
        const auto child = std::to_array<uint8_t>({0x48, 0x89, 0xf8, 0xc3}); // mov rax,rdi; ret
        std::copy(child.begin(), child.end(), elf.bytes.begin() + worker);
        elf.bytes[fail] = 0xcc; // forbidden trap on any mismatch
        auto check_zero = [&] { emit({0x85, 0xc0, 0x0f, 0x85}); displacement(fail); };
        emit({0x41, 0xbc}); elf.put(pc, iterations); pc += 4; // mov r12d,iterations
        const auto repeat = pc;
        emit({0x48, 0x8d, 0x3d}); displacement(handle); // lea rdi,[handle]
        emit({0x31, 0xf6, 0x48, 0x8d, 0x15}); displacement(worker); // xor esi,esi; lea rdx,[worker]
        emit({0x4c, 0x89, 0xe1, 0x45, 0x31, 0xc0}); // mov rcx,r12; xor r8d,r8d
        call(create);
        check_zero();
        emit({0x48, 0x8b, 0x3d}); displacement(handle); // mov rdi,[handle]
        emit({0x48, 0x8d, 0x35}); displacement(result); // lea rsi,[result]
        call(join);
        check_zero();
        emit({0x4c, 0x39, 0x25}); displacement(result); // cmp [result],r12
        emit({0x0f, 0x85}); displacement(fail);
        emit({0x41, 0xff, 0xcc, 0x0f, 0x85}); displacement(repeat);
        emit({0x48, 0x8b, 0x3d}); displacement(handle);
        call(missing);
        return elf;
    }
    if (archive) {
        constexpr char path[] = "/app0/test.pack";
        std::memcpy(elf.bytes.data() + 0x4200, path, sizeof(path));
        emit({0x48, 0x8d, 0x3d}); displacement(0x4200); // rdi = path
        emit({0x31, 0xf6, 0x31, 0xd2});
        call(open_file);
        emit({0x89, 0xc7, 0x48, 0x8d, 0x35}); displacement(0x4300);
        emit({0xba, 4, 0, 0, 0, 0xb9, 37, 0, 0, 0}); // four bytes at offset 37
        call(pread_file);
        // Report guest-observed bytes and returned count at the known stop.
        emit({0x89, 0xc6, 0x8b, 0x3d}); displacement(0x4300);
        call(missing);
        return elf;
    }
    if (mode == "worker") {
        // Null output and entry. The kernel provider returns EINVAL.
        emit({0x31, 0xff, 0x31, 0xf6, 0x31, 0xd2});
        call(create);
    }
    // atexit(nullptr) succeeds without adding a registration. Pass the
    // decreasing counter in RSI to verify the order of retained calls.
    emit({0x41, 0xbc}); // mov r12d, iterations
    elf.put(pc, iterations);
    pc += 4;
    const auto loop = pc;
    emit({0x31, 0xff, 0x44, 0x89, 0xe6}); // xor edi,edi; mov esi,r12d
    if (mode != "slices") call(on_exit); // CPU-only loop for budget tracing
    emit({0x41, 0xff, 0xcc, 0x0f, 0x85}); // dec r12d; jnz loop
    displacement(loop);
    if (mode == "fallback") {
        // LAHF runs in Unicorn. Expose the flags from CMP to the final import.
        emit({0x39, 0xc0, 0x9f, 0x0f, 0xb6, 0xf4}); // cmp eax,eax; lahf; movzx esi,ah
    }
    if (mode == "fault") {
        emit({0x31, 0xc0, 0x48, 0x8b, 0x00}); // xor eax,eax; mov rax,[rax]
    }
    emit({0xbf, 1, 0, 0, 0}); // mov edi,1 (non-executable callback)
    call(mode == "invalid" ? on_exit : missing);
    return elf;
}

void write_image(const std::filesystem::path& path, const Elf& image) {
    std::ofstream out(path, std::ios::binary);
    out.exceptions(std::ios::badbit | std::ios::failbit);
    out.write(reinterpret_cast<const char*>(image.bytes.data()), image.bytes.size());
    out.close();
}
}

int main(int argc, char** argv) try {
    if (argc < 3 || argc > 4) return 2;
    std::string_view mode = argc == 4 ? argv[3] : "";
    if (!mode.empty() && mode != "invalid" && mode != "worker" && mode != "fault" && mode != "archive" &&
        mode != "indirect" && mode != "recycle" && mode != "clock" && mode != "slices" && mode != "fallback") return 2;
    uint32_t iterations{};
    std::string_view n = argv[2];
    const auto end = n.data() + n.size();
    auto result = std::from_chars(n.data(), end, iterations);
    if (result.ec != std::errc{} || result.ptr != end || !iterations) return 2;
    const std::filesystem::path root(argv[1]);
    if (!std::filesystem::create_directory(root)) return 2;
    std::filesystem::create_directory(root / "sce_module");
    std::filesystem::create_directory(root / "sce_sys");
    if (!(std::ofstream(root / "sce_sys/param.json") << "{}")) return 1;
    write_image(root / "sce_module/libc.prx", scoped_fixture::libc_image(true));
    write_image(root / "eboot.bin", app(iterations, mode));
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
