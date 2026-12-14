#pragma once
#include "runtime/agc_relocate.hpp"
#include "services/memory.hpp"

inline void test_agc_relocate_variant(bool surface) {
    using namespace ps5;
    constexpr uint64_t stack = 0x100000, dcb = 0x110000, base = 0x400000, size = 4 * 1024 * 1024;
    constexpr uint64_t desc = stack + 0x408, bottom = desc + 56, up = base + 0x100;
    constexpr uint64_t bytes = sizeof(runtime::scratch_words);
    auto engine = cpu::unicorn();
    engine->map(stack, 16384, 6);
    engine->map(dcb, 16384, 6);
    engine->map(base, size, 6);
    auto put = [&](uint64_t address, const auto& value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    cpu::Registers r{.rsp = desc - 0x50, .rdi = up, .rsi = bottom, .rdx = bytes};
    std::array<uint64_t, 4> saved{dcb, bottom + 60, bottom, bottom + 40};
    std::array<uint64_t, 7> source{bottom, bottom + 0x400, bottom + bytes, bottom + 0x400, 0x1234};
    std::array<uint64_t, 7> target{base, base + size, up, base + size - 12288, 0, 0, 0xabcd000000000001};
    auto words = runtime::scratch_words;
    if (surface) words[16] = 0x52d;
    put(r.rsp + 8, saved);
    put(bottom, words);
    put(desc, source);
    put(dcb, target);
    auto valid = [&] { return runtime::valid_scratch_copy(*engine, r, dcb, base, desc, surface); };
    auto reject = [&] {
        if (valid()) throw std::runtime_error("invalid scratch relocation accepted");
    };
    reject(); // CPU-only destination.
    engine->protect_data(base, size, 6);
    if (runtime::valid_scratch_copy(*engine, r, dcb, base, desc, !surface))
        throw std::runtime_error("wrong scratch relocation variant");
    if (!valid()) throw std::runtime_error("valid scratch relocation rejected");
    for (auto field : {&r.rsp, &r.rsi, &r.rdi, &r.rdx}) {
        ++*field;
        reject();
        --*field;
    }
    auto mutate = [&](uint64_t address, auto& fields) {
        for (auto& field : fields) {
            ++field;
            put(address, fields);
            reject();
            --field;
        }
        put(address, fields);
    };
    mutate(r.rsp + 8, saved);
    mutate(bottom, words);
    source[2] -= 4;
    put(desc, source);
    reject();
    source[2] += 4;
    put(desc, source);
    for (auto [index, value] : std::array<std::array<uint64_t, 2>, 6>{{
             {0, base + 4}, {1, base + size + 4}, {2, up + 4}, {3, up + bytes},
             {3, base + size}, {6, UINT32_MAX}}}) {
        auto bad = target;
        bad[index] = value;
        put(dcb, bad);
        reject();
    }
    put(dcb, target);
    std::array<uint8_t, bytes> data{};
    if (!valid() || engine->memory().read(up, data) != cpu::CopyResult::ok || data != decltype(data){})
        throw std::runtime_error("scratch validation modified the command buffer");
    services::guest_memcpy(engine->memory(), r.rdi, r.rsi, r.rdx);
    if (!valid() || engine->memory().read(up, data) != cpu::CopyResult::ok ||
        data != std::bit_cast<decltype(data)>(words))
        throw std::runtime_error("wrong relocated words or cursor");
    engine->protect_data(stack, 16384, 6);
    reject();
}

inline void test_agc_relocate() {
    test_agc_relocate_variant(false);
    test_agc_relocate_variant(true);
}
