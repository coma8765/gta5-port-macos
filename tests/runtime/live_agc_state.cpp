#include "live_reuse.hpp"
#include <iostream>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
struct EmptyTree final : content::Tree {
    std::vector<content::Entry> list(std::string_view) const override { return {}; }
    std::optional<content::Entry> stat(std::string_view) const override { return {}; }
    content::Bytes read(std::string_view, uint64_t, size_t) const override {
        throw std::runtime_error("unexpected file access");
    }
};

void check(bool ok) {
    if (!ok) throw std::runtime_error("live_agc_state_failed");
}

template<class T> T read(cpu::Engine& e, uint64_t address) {
    std::array<uint8_t, sizeof(T)> bytes;
    e.read(address, bytes);
    return std::bit_cast<T>(bytes);
}
}

int main() try {
    const EmptyTree tree;
    LiveReuse providers(tree);
    auto engine = cpu::unicorn();
    constexpr uint64_t base = 0x200000, page = 16384, packets = base + 256;
    constexpr uint64_t pattern = base + 512, dst = base + 768;
    engine->map(base, page, 6);
    engine->protect_data(base, page, 6);
    auto write = [&](uint64_t at, const auto& value) {
        engine->write(at, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    auto call = [&](std::string_view nid, const cpu::Registers& r) {
        const auto& entries = services::progression_imports;
        const auto entry = std::ranges::find(entries, nid, &services::ProgressionImport::nid);
        check(entry != entries.end() && entry->group == services::ProviderGroup::reuse);
        return providers.call(*entry, *engine, r, {}, false);
    };
    auto reject = [&](std::string_view nid, const cpu::Registers& r, std::string_view reason) {
        try { call(nid, r); }
        catch (const std::runtime_error& e) { check(e.what() == reason); return; }
        check(false);
    };

    constexpr auto fill = "6nths4DHNrs", cx = "AAeX-U5-P3M", update = "vieBRwlh1Lw", fuse = "fd5Bp5tGTgo";
    write(base, std::array<uint64_t, 7>{packets, pattern, packets, pattern});
    write(pattern, std::array<uint32_t, 4>{1,2,3,4});
    write(dst, UINT64_MAX);
    check(call(fill, {.rdi=base,.rsi=dst,.rdx=pattern,.rcx=32}) == packets);
    using Packet = std::array<uint32_t, 12>;
    check(read<Packet>(*engine, packets) == Packet{0xc00a3700,0x100200,dst,0,1,2,3,4,1,2,3,4});
    check(read<uint64_t>(*engine, dst) == UINT64_MAX);
    reject(fill, {.rdi=base,.rsi=dst,.rdx=pattern,.rcx=15}, "invalid_agc_memset_exclusive");
    reject(fill, {.rdi=base,.rsi=dst,.rdx=base+page-8,.rcx=16}, "invalid_agc_memset_exclusive");
    check(read<uint64_t>(*engine, base + 16) == packets + sizeof(Packet));

    check(call(cx, {.rdi=dst,.rsi=1,.rdx=2}) == 0);
    check(read<uint64_t>(*engine, dst) == 0xffffffff11000100ull);
    check(call(cx, {.rdx=1}) == 0x80890001u);
    check(call(cx, {.rdx=1,.rcx=1}) == 0);
    check(call(cx, {.rdx=1,.rcx=2}) == 0x80890001u);
    check(call(cx, {.rsi=2,.rdx=1}) == 0);

    constexpr uint64_t a = base + 1024, b = a + 256;
    write(a + 56, a + 96);
    write(a + 86, uint16_t{1});
    write(a + 96, 0x00200305u);
    write(b + 48, b + 96);
    write(b + 80, 1u);
    write(b + 96, 0x80200005u);
    write(dst + 8, UINT64_MAX);
    check(call(update, {.rdi=dst,.rsi=a,.rdx=b}) == 0);
    check(read<uint32_t>(*engine, dst) == 0x191 && read<uint32_t>(*engine, dst+4) == 0x02480203);
    check(read<uint64_t>(*engine, dst + 8) == UINT64_MAX);
    write(b + 80, 33u);
    reject(update, {.rdi=dst,.rsi=a,.rdx=b}, "invalid_scoped_interp");

    constexpr cpu::Registers args{.rdi=dst,.rsi=a,.rdx=b,.rcx=pattern};
    reject(fuse, args, "invalid_agc_shader_half");
    auto half = [&](uint64_t header, uint8_t type, uint32_t code_size, const auto& regs) {
        write(header, std::array<uint8_t, 256>{});
        write(header, 0x0000001834333231ull);
        write(header + 32, 64ull);
        write(header + 40, 120ull);
        write(header + 64, 256u);
        write(header + 68, code_size);
        write(header + 88, uint16_t{16});
        write(header + 90, type);
        write(header + 92, uint8_t(sizeof(regs) / 8));
        write(header + 96, regs);
        check(providers.halves.create(*engine, {.rdi=base+64,.rsi=header,.rdx=header+1024}) == 0);
    };
    half(a, 5, 8, std::array<uint32_t,8>{0x100,1,0x100,2,0x10a,9,0x10b,14});
    half(b, 7, 8, std::array<uint32_t,16>{0x108,0,0x109,0,0x100,0,0x100,0,0x10a,3,0x10b,0,0x148,0,0x149,0});
    check(call(fuse, {.rdi=dst,.rsi=b,.rdx=a,.rcx=pattern}) == 0x8a6c0008u);
    check(call(fuse, args) == 0);
    check(read<uint8_t>(*engine, dst+90) == 3 && read<uint64_t>(*engine, dst+32) == pattern);
    check(read<uint32_t>(*engine, pattern+20) == 1 && read<uint32_t>(*engine, pattern+28) == 2);
    write(a + 100, 42u);
    reject(fuse, args, "invalid_agc_shader_half");

    // A failed GS publication rolls back both SH scratch and program storage.
    constexpr uint64_t c = b + 256, d = c + 256;
    write(c+1024, std::array<uint32_t,9>{0xbe800380,0xbe802006,0xbf9f0000,0x65726162,0x746f6f66,0,0,0,12});
    write(d+1024, 0xbf9f0000bf810000ull);
    half(c, 4, 36, std::array<uint32_t,4>{0x8a,9,0x8b,14});
    half(d, 6, 8, std::array<uint32_t,12>{0x88,0,0x89,0,0x8a,3,0x8b,0,0xc8,0,0xc9,0});
    const auto before = read<Packet>(*engine, pattern);
    reject(fuse, {.rdi=base+page,.rsi=c,.rdx=d,.rcx=pattern}, "invalid_agc_fusion_output");
    check(read<Packet>(*engine, pattern) == before);
    constexpr cpu::Registers gs{.rdi=dst,.rsi=c,.rdx=d,.rcx=pattern};
    check(call(fuse, gs) == 0);
    const auto program = read<uint64_t>(*engine, dst+16);
    check(engine->gpu_readable(program,264) && !engine->gpu_writable(program,264));
    check(read<uint64_t>(*engine, program+256) == read<uint64_t>(*engine, d+1024));
    check(call(fuse, gs) == 0 && read<uint64_t>(*engine, dst+16) == program);
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    std::cerr << e.what() << '\n';
    return 1;
}
