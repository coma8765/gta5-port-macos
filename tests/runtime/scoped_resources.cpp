#include "scoped_resources.hpp"
#include <iostream>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
void check(bool value, int line = __builtin_LINE()) {
    if (!value) throw std::runtime_error("capture assertion at " + std::to_string(line));
}
}

int main() try {
    constexpr uint32_t slot = 0x100000, base = 0x40000000, code = base + 4096;
    constexpr uint32_t label = base + 64, indices = base + 128, table = base + 192;
    constexpr uint32_t vdesc = base + 256, vertices = base + 512, texture = base + 65536;
    constexpr uint32_t target = base + 131072, large = base + 262144, header = slot + 128;
    auto engine = cpu::unicorn();
    engine->map(slot, 0x4000, 6);
    auto write = [&](uint64_t address, auto value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    services::ScopedMap mappings;
    auto all = [](uint64_t, uint64_t) { return true; };
    write(slot, uint64_t(base));
    check(!mappings.map(*engine, {.rdi=slot, .rsi=8<<20, .rdx=0x32, .rcx=0x10}, all, all));
    write(label, uint64_t(77));
    write(indices, uint64_t(99));
    write(table, std::array<uint32_t, 8>{8, code >> 8, 9, 0, 0x94, vdesc, 0x95, 0});
    write(vdesc, std::array<uint32_t, 8>{vertices, 32<<16, 4, 0x4dfac,
                                        vertices+16, 32<<16, 4, 0x38fac});
    write(vertices, uint32_t(87));
    write(texture, uint32_t(61));
    write(target, uint32_t(62));
    write(large, uint32_t(63));
    // Invented pixel metadata with one relocated SH program pair.
    std::array<uint32_t, 28> blob{};
    blob[0] = 0x34333231;
    blob[1] = 0x18;
    blob[8] = 96-32;
    blob[16] = sizeof(blob);
    blob[17] = 16;
    blob[22] = 1u << 16;
    blob[23] = 2;
    blob[24] = 8;
    blob[26] = 9;
    write(header, blob);
    write(code, uint32_t(0xbf810000));
    services::ScopedShader shaders;
    check(!shaders.create(engine->memory(), slot+8, header, code, [](auto...) { return true; }));

    auto make = [=](std::vector<uint32_t> words) {
        return gpu::SubmissionCapture{gpu::Origin::live, 1, 1, 0x7000, {base+8192, std::move(words)}};
    };
    auto first = make({0xc0036300, table, 0, 0x80000000, 4,
                       0xc0087600, 0x0c, texture >> 8, 56u << 20, 0, 0x91b00fac, 0, 0x700000, 0, 0,
                       0xc0016900, 0x318, target >> 8,
                       0xc0016900, 0x390, 0,
                       0xc0016900, 0x3b0, 0,
                       0xc0016900, 0x3b8, 0x4dc6c000,
                       0xc0016900, 0x31c, 0x8028,
                       0xc0002a00, 0, 0xc0012600, indices, 0});
    ScopedResourceState state;
    auto setup = capture_resources(*engine, mappings, first, shaders, &state);
    check(setup.missing.empty() && setup.overflow.empty());
    check(first.resources.size() == 1 && first.resources[0].address == table);
    auto second = make({0xc0033500, 4, 0, 3, 0, 0xc0012d00, 3, 2,
                        0xc0064900, 0x528, 0x40000000, label, 0, 1, 0, 0,
                        0xc0053c00, 0x13, label, 0, 1, UINT32_MAX, 0x19,
                        0xc0055000, 0, large, 0, 0x50000000, 0, 5<<20});
    auto saved = capture_resources(*engine, mappings, second, shaders, &state);
    check(gpu::decode_submission(gpu::encode_submission(second)) == second);
    auto verify = [&](uint64_t address, size_t bytes, uint8_t value) {
        auto it = std::ranges::find(second.resources, address, &gpu::Resource::address);
        check(it != second.resources.end() && it->bytes.size() == bytes && it->bytes[0] == value);
    };
    verify(indices, 6, 99);
    verify(label, 8, 77);
    verify(code, 16, 0);
    verify(header, sizeof(blob), 0x31);
    verify(vdesc, 32, uint8_t(vertices));
    verify(vertices, 128, 87);
    verify(texture, 65536, 61);
    verify(target, 65536, 62);
    check(saved.missing.size() == 1 && saved.missing[0].address == 0x50000000);
    check(saved.overflow.size() == 1 && saved.overflow[0].address == large &&
          saved.overflow[0].bytes.size() == (5<<20) && saved.overflow[0].bytes[0] == 63);
    second = make({0xc0087600, 0x4c, vertices, 32<<16, 4, 0x4dfac, vertices+16, 32<<16, 4, 0x38fac,
                   0xc0087600, 0x0c, texture >> 8, 56u << 20, 1u<<31, 0x90000fac, 63, 0, 0, 0,
                   0xc0016900, 0x318, target >> 8, 0xc0016900, 0x390, 0,
                   0xc0016900, 0x3b0, 63 << 14, 0xc0016900, 0x3b8, 0x09000000,
                   0xc0016900, 0x31c, 0x8028, 0xc0012d00, 3, 2});
    auto linear = capture_resources(*engine, mappings, second, shaders);
    check(linear.missing.empty() && linear.overflow.empty());
    verify(vertices, 96, 87);
    verify(texture, 256, 61);
    verify(target, 256, 62);
    std::array<uint8_t, 8> actual{};
    engine->read(label, actual);
    check(std::bit_cast<uint64_t>(actual) == 77 && !engine->began_execution());
    return 0;
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    std::cerr << e.what() << '\n';
    return 1;
} catch (const gpu::Error& e) {
    std::cerr << e.reason << '\n';
    return 1;
}
