#pragma once

#include "runtime/agc_queue.hpp"
#include "services/video_out.hpp"

#include <array>
#include <cstdint>

namespace ps5::runtime {
inline constexpr auto wait_safe_nid = "MWiElSNE8j8";

inline bool wait_safe_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           services::runtime_function_binding(binding, trap, "libSceAgc.prx", wait_safe_nid);
}

// AnyPS5 7251c7a862859da6026950850db2287ae027ba14,
// libSceAgc/DcbFlow/src/Control.cpp:57-64. This records the driver's internal
// rendering-wait packet; it does not wait, complete, or present anything.
inline uint64_t agc_wait_safe(cpu::Engine& engine, const cpu::Registers& args,
                               const services::VideoOut& video) {
    const auto handle = static_cast<uint32_t>(args.rsi);
    const auto index = static_cast<uint32_t>(args.rdx);
    if (args.rdi && !video.lookup(handle)) return 0;
    return append_agc_packet(engine, args.rdi,
                             std::array<uint32_t, 4>{0xc0021018u, handle, index, 0});
}
}
