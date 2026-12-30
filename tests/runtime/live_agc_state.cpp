#include "live_reuse.hpp"
#include "checkpoint/archive.hpp"
#include "services/scoped_agc.hpp"
#include <iostream>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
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
    LiveReuse providers;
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
    reject(fill, {.rdi=base,.rsi=dst,.rdx=pattern}, "invalid_agc_memset_exclusive");
    reject(fill, {.rdi=base,.rsi=dst+2,.rdx=pattern,.rcx=16}, "invalid_agc_memset_exclusive");
    reject(fill, {.rdi=base,.rsi=dst,.rdx=pattern,.rcx=15}, "invalid_agc_memset_exclusive");
    reject(fill, {.rdi=base,.rsi=dst,.rdx=base+page-8,.rcx=16}, "invalid_agc_memset_exclusive");
    reject(fill, {.rdi=base,.rsi=base+page-12,.rdx=pattern,.rcx=16}, "invalid_agc_memset_exclusive");
    check(read<uint64_t>(*engine, base + 16) == packets + sizeof(Packet));

    // Largest whole-block WRITE_DATA packet. Keep the header and payload
    // inside the DCB, even when the next 16-byte block is GPU-writable.
    constexpr uint64_t large = base + 2*page, end = large + 4*page;
    engine->map(large, 8*page, 6);
    engine->protect_data(large, 8*page, 6);
    write(base, std::array<uint64_t, 7>{large, end, large, end});
    reject(fill, {.rdi=base,.rsi=end,.rdx=pattern,.rcx=4*page}, "invalid_agc_memset_exclusive");
    check(call(fill, {.rdi=base,.rsi=end,.rdx=pattern,.rcx=4*page-16}) == large);
    check(read<uint32_t>(*engine, large) == 0xfffe3700 && read<uint64_t>(*engine, base+16) == end);
    write(pattern, UINT64_MAX);
    check(read<std::array<uint32_t,4>>(*engine, end-16) == std::array<uint32_t,4>{1,2,3,4});
    reject(fill, {.rdi=base,.rsi=end,.rdx=pattern,.rcx=16}, "unsupported_agc_command_capacity");
    check(read<uint64_t>(*engine, end) == 0 && read<uint64_t>(*engine, base+16) == end);

    check(call(cx, {.rdi=dst,.rsi=1,.rdx=2}) == 0);
    check(read<uint64_t>(*engine, dst) == 0xffffffff11000100ull);
    check(call(cx, {.rdx=1}) == 0x80890001u);
    check(call(cx, {.rdx=1,.rcx=1}) == 0);
    check(call(cx, {.rdx=1,.rcx=2}) == 0x80890001u);
    check(call(cx, {.rsi=2,.rdx=1}) == 0);
    write(dst + 8, UINT64_MAX);
    check(!call(cx, {.rdi=dst,.rsi=0x3bf,.rdx=UINT32_MAX}));
    check(read<uint64_t>(*engine,dst) == 0x08c6c000 && read<uint64_t>(*engine,dst+8) == UINT64_MAX);
    check(call(cx, {.rdi=base+page-4,.rsi=1,.rdx=3}) == 0x80890001u);
    for (uint32_t first : {7u,13u}) {
        services::ScopedAgc agc;
        auto initialize = [&](uint32_t version) { check(!agc.initialize(engine->memory(),0,version)); };
        auto sample = [&](uint32_t instance, uint32_t expected) {
            write(dst, UINT64_MAX);
            check(!live_default_cx(engine->memory(), {.rdi=dst,.rsi=0x109,.rdx=0x10a,.rcx=instance},
                                   agc.cx_versions()));
            check(read<uint64_t>(*engine, dst) == (0xffffffff00000000ull | expected));
        };
        initialize(first);
        initialize(first);
        sample(0, first == 7 ? 8 : 16);
        sample(1, UINT32_MAX);
        initialize(first == 7 ? 13 : 7);
        initialize(first);
        char path[] = "agc-state-XXXXXX";
        const int fd = mkstemp(path);
        check(fd >= 0 && !close(fd) && !unlink(path));
        auto visit = [&](auto& ar) { ar(agc); };
        checkpoint::Archive{}.save(path, {}, visit);
        agc = {};
        checkpoint::Archive{}.load(path, {}, visit);
        check(!unlink(path));
        sample(0, first == 7 ? 8 : 16);
        sample(1, first == 7 ? 16 : 8);
    }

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
    write(b + 80, 0u);
    check(!call(update, {.rdi=dst,.rdx=b}) && read<uint32_t>(*engine,dst+4) == 0x02480203);
    write(b + 80, 2u);
    write(b + 100, 6u);
    reject(update, {.rdi=base+page-8,.rsi=a,.rdx=b}, "invalid_scoped_interp");
    // Alias the semantic array. Both inputs must be snapshotted before
    // writing the first register pair, and the unused tail must survive.
    write(b + 112, UINT64_MAX);
    check(!call(update, {.rdi=b+96,.rsi=a,.rdx=b}));
    check(read<std::array<uint32_t,4>>(*engine,b+96) == std::array<uint32_t,4>{0x191,0x02480203,0x192,0x20});
    check(read<uint64_t>(*engine,b+112) == UINT64_MAX);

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
