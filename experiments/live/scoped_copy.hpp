#pragma once

#include "scoped_dma.hpp"
#include <string_view>

namespace ps5::runtime::live_profile {
// ps5rs libSceAgc.txt. DCB/ACB CopyData, DCB StallCommandBufferParser,
// DCB Push/Pop, ACB Push/Pop, DCB/ACB SetMarker.
inline constexpr std::array<std::string_view, 9> scoped_copy_nids{
    "1rZSWUv1IRc", "qzMN2XKGA4k", "u2T2DiA5hRI",
    "+kSrjIVxKFE", "H7uZqCoNuWk", "cpCILPya5Zk", "6mFxkVqdmbQ",
    "QhCbS4X9Rl8", "xAeBOa0A3kk"
};

namespace scoped_detail {
// AnyPS5 7251c7a8 libSceAgc/Command/src/Memory.cpp, WriteCopyData.
// Only the three ABI stack arguments are dereferenced. Packet addresses
// are guest GPU operands and can also encode register offsets or immediates.
inline uint64_t append_copy_data(cpu::Engine& engine, const cpu::Registers& args,
                                 ScopedStackBounds stack, bool compute) {
    check_scoped_stack(args.rsp, 24 + sizeof(uint8_t), stack);
    const auto source = dcb_stack<uint64_t>(engine, args.rsp, 8);
    const auto size = dcb_stack<uint8_t>(engine, args.rsp, 16) & 1u;
    const auto confirm = dcb_stack<uint8_t>(engine, args.rsp, 24) & 1u;
    const auto shift = compute ? 0 : 1;
    const auto src = (uint32_t(args.r8) >> shift) & 15u;
    const auto dst = (uint32_t(args.rsi) >> shift) & 15u;
    const auto unit = compute ? 0u : uint32_t(args.r8) & 1u;
    if (!compute && src == 5 && !size && source >> 32)
        throw std::runtime_error("invalid_scoped_copy_immediate");
    const auto control = src | (dst << 8) | ((uint32_t(args.r9) & 3u) << 13) |
                         (size << 16) | (confirm << 20) | ((uint32_t(args.rdx) & 3u) << 25) |
                         (unit << 30);
    return scoped_append(engine, args, std::array<uint32_t, 6>{0xc0044000, control,
        uint32_t(source), uint32_t(source >> 32), uint32_t(args.rcx), uint32_t(args.rcx >> 32)}, stack);
}

// DcbState/src/Marker.cpp and Acb/src/Control.cpp. Both push forms use
// AnyPS5's custom NOP encoding. Snapshot text before touching the buffer.
// Set includes an internal NOP pop, distinct from the standalone tag.
inline uint64_t append_marker(cpu::Engine& engine, const cpu::Registers& args,
                              ScopedStackBounds stack, bool set) {
    std::vector<uint32_t> words{0};
    for (uint32_t i = 0; ; ++i) {
        if (i == 0x10000) throw std::runtime_error("scoped_marker_too_long");
        uint8_t c{};
        if (args.rsi && (args.rsi > UINT64_MAX - i ||
            engine.memory().read(args.rsi + i, {&c, 1}) != cpu::CopyResult::ok))
            throw std::runtime_error("invalid_scoped_marker_text");
        if (i % 4 == 0) words.push_back(0);
        if (!c) break;
        words.back() |= uint32_t(c) << (8 * (i % 4));
    }
    words[0] = 0xc000102cu | ((uint32_t(words.size()) - 2) << 16);
    // Commit both records together or neither if the scoped allocator
    // cannot accommodate their combined extent.
    if (set) words.insert(words.end(), {0xc0001030, 0});
    return scoped_append(engine, args, words, stack);
}
}

inline uint64_t scoped_copy(cpu::Engine& engine, std::string_view nid, const cpu::Registers& args,
                            ScopedStackBounds stack = {}) {
    const auto& [draw, compute, stall, dpush, dpop, apush, apop, dset, aset] = scoped_copy_nids;
    if (nid == draw || nid == compute)
        return scoped_detail::append_copy_data(engine, args, stack, nid == compute);
    // DcbFlow/src/Sync.cpp, sceAgcDcbStallCommandBufferParser.
    if (nid == stall)
        return scoped_append(engine, args, std::array<uint32_t, 2>{0xc0004200, 0}, stack);
    if (nid == dpop || nid == apop)
        return scoped_append(engine, args, std::array<uint32_t, 3>{
            nid == dpop ? 0xc0017904u : 0xc0017900u, 0x342, 0xc2000000}, stack);
    if (nid == dpush || nid == apush || nid == dset || nid == aset)
        return scoped_detail::append_marker(engine, args, stack, nid == dset || nid == aset);
    throw std::runtime_error("unsupported_scoped_copy");
}
}
