#pragma once
#include "runtime/agc_direct.hpp"
#include <string_view>

inline void test_agc_direct() {
    using namespace ps5;
    constexpr uint64_t desc = 0x20000, buffer = 0x100030000ull, page = 16384;
    constexpr uint64_t up = buffer + page - 8; // Header and payload on separate pages.
    const cpu::Registers args{.rdi = desc, .rsi = 0x8c, .rcx = 12};
    auto engine = cpu::unicorn();
    engine->map(desc, page, 6);
    engine->map(buffer, 2 * page, 6);
    engine->protect_data(buffer, page, 6);
    auto put = [&](uint64_t address, const auto& value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    std::array<uint64_t, 7> descriptor{buffer, up + 60, up, 0, 0, 0, 1};
    std::array<uint32_t, 16> words{};
    for (unsigned i = 0; i < words.size(); ++i) words[i] = 0x12340000 + i;
    put(up - 4, words);
    put(desc, descriptor);
    auto verify = [&] {
        std::array<uint8_t, sizeof(words)> data{};
        std::array<uint8_t, sizeof(descriptor)> state{};
        engine->read(up - 4, data);
        engine->read(desc, state);
        if (data != std::bit_cast<decltype(data)>(words) ||
            state != std::bit_cast<decltype(state)>(descriptor))
            throw std::runtime_error("wrong SH direct payload or cursor");
    };
    auto reject = [&](const cpu::Registers& input, std::string_view reason,
                      decltype(&runtime::agc_sh_direct) call = runtime::agc_sh_direct) {
        try {
            call(*engine, input);
        } catch (const std::runtime_error& e) {
            if (e.what() != reason) throw;
            verify();
            return;
        }
        throw std::runtime_error("invalid SH direct reservation accepted");
    };
    reject(args, "invalid_agc_packet_range");
    engine->protect_data(buffer + page, page, 4);
    reject(args, "agc_packet_unwritable");
    engine->protect_data(buffer + page, page, 6);
    auto other = args;
    other.rdx = buffer;
    reject(other, "unsupported_agc_sh_direct");
    other = args;
    ++other.rsi;
    reject(other, "unsupported_agc_sh_direct");
    other = args;
    --other.rcx;
    reject(other, "unsupported_agc_sh_direct");
    descriptor[3] = up + 56;
    put(desc, descriptor);
    reject(args, "unsupported_agc_command_capacity");
    descriptor[3] = 0;
    put(desc, descriptor);
    engine->protect_data(desc, page, 4);
    reject(args, "agc_cursor_unwritable");
    engine->protect_data(desc, page, 6);
    if (runtime::agc_sh_direct(*engine, args) != up)
        throw std::runtime_error("wrong SH direct packet address");
    descriptor[2] += 56;
    words[1] = 0xc00c7600;
    words[2] = 0x8c;
    verify();
    descriptor[2] = up;
    put(desc, descriptor);
    other = args;
    other.rsi = 12;
    if (runtime::agc_sh_direct(*engine, other) != up)
        throw std::runtime_error("wrong PS packet address");
    descriptor[2] += 56;
    words[2] = 12;
    verify();

    constexpr uint64_t stack = 0x40000, source = stack + page - 32;
    engine->map(stack, page, 6);
    const cpu::Registers upload{.rsp = source - 136, .rdi = desc, .rsi = 0x240, .rdx = source, .rcx = 8};
    const std::array<uint32_t, 8> payload{1, 0xffffffff, 0, 0x80000000, 42, 0x7f800001, 7, 0xdecafbad};
    put(source, payload);
    descriptor[2] = up;
    put(desc, descriptor);
    reject(upload, "unsupported_agc_sh_direct");
    for (auto field : {&cpu::Registers::rsp, &cpu::Registers::rsi, &cpu::Registers::rdx, &cpu::Registers::rcx}) {
        auto bad = upload;
        ++(bad.*field);
        reject(bad, "unsupported_agc_sh_upload", runtime::agc_sh_upload);
    }
    auto split = upload;
    split.rsp += 16;
    split.rdx += 16;
    reject(split, "unreadable_agc_sh_upload", runtime::agc_sh_upload);
    engine->protect_data(desc, page, 4);
    reject(upload, "agc_cursor_unwritable", runtime::agc_sh_upload);
    engine->protect_data(desc, page, 6);
    if (runtime::agc_sh_upload(*engine, upload) != up)
        throw std::runtime_error("wrong SH upload packet address");
    descriptor[2] += 40;
    words[1] = 0xc0087600;
    words[2] = 0x240;
    for (size_t i = 0; i < payload.size(); ++i) words[3 + i] = payload[i];
    verify();
}
