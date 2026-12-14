#pragma once
#include "runtime/agc_queue.hpp"

namespace ps5::runtime {
// StonedModder/ps5-3.20_libs, libSceAgc.c:1430,1439.
inline constexpr auto compute_list_nid = "UZbQjYAwwXM";
inline constexpr auto compute_dispatch_nid = "k3GhuSNmBLU";
inline bool compute_list_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           services::runtime_function_binding(binding, trap, "libSceAgc.prx", compute_list_nid);
}
inline bool compute_dispatch_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           services::runtime_function_binding(binding, trap, "libSceAgc.prx", compute_dispatch_nid);
}

// AnyPS5 7251c7a862859da6026950850db2287ae027ba14, core/libs/prx/libSceAgc/
// Cb/src/Dispatch.cpp:11-16 and tests/Commands.cpp:1445-1461.
inline uint64_t agc_compute_dispatch(cpu::Engine& engine, const cpu::Registers& args) {
    if (args.rsi > UINT32_MAX || args.rdx != 1 || args.rcx != 1 || args.r8 > UINT32_MAX)
        throw std::runtime_error("unsupported_compute_dispatch");
    return append_agc_packet(engine, args.rdi, std::array<uint32_t, 5>{
        0xc0031500, uint32_t(args.rsi), 1, 1, (uint32_t(args.r8) & 0xa038u) | 0x41u});
}

// AnyPS5, Cb/src/Registers.cpp:39-40 and Command/src/Packet.cpp:93-99,270-306.
// Snapshot the verified shader list before writing. Keep repeated offsets
// in guest order and publish all six SET_SH_REG packets together.
inline uint64_t agc_compute_list(cpu::Engine& engine, const cpu::Registers& args) {
    constexpr std::array<size_t, 6> runs{2, 1, 1, 2, 1, 3};
    using Registers = std::array<std::array<uint32_t, 2>, 10>;
    std::array<uint8_t, sizeof(Registers)> bytes{};
    if (args.rdx != 10 || !args.rsi || engine.memory().read(args.rsi, bytes) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_compute_list");
    const auto pairs = std::bit_cast<Registers>(bytes);
    auto offset = [&](size_t i) { return pairs[i][0] & 0xffffu; };
    std::array<uint32_t, pairs.size() + 2 * runs.size()> words{};
    size_t first = 0, out = 0;
    for (auto count : runs) {
        size_t end = first + 1;
        while (end < pairs.size() && offset(end) == offset(end - 1) + 1) ++end;
        if (end - first != count) throw std::runtime_error("unsupported_compute_register_run");
        words[out++] = 0xc0007600u | (uint32_t(count) << 16);
        words[out++] = offset(first);
        while (first < end) words[out++] = pairs[first++][1];
    }
    return append_agc_packet(engine, args.rdi, words);
}
}
