#pragma once

#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"

#include <bit>
#include <optional>

namespace ps5::services {
inline constexpr auto user_service_initialize_nid = "j3YMu1MVNNo";

inline bool user_service_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceUserService.prx", user_service_initialize_nid);
}

// Only the observed four-byte initialization record is supported. The
// priority belongs to the guest session and never changes host scheduling.
class UserService {
    std::optional<uint32_t> priority_;
public:
    std::optional<uint32_t> priority() const { return priority_; }

    uint32_t initialize(cpu::GuestMemory& memory, uint64_t address) {
        if (priority_) throw std::runtime_error("user_service_already_initialized");
        std::array<uint8_t, 4> bytes{};
        if (!address || memory.read(address, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("user_service_unreadable");
        static_assert(std::endian::native == std::endian::little);
        auto priority = std::bit_cast<uint32_t>(bytes);
        if (priority != 700) throw std::runtime_error("unsupported_user_service_priority");
        priority_ = priority;
        return 0;
    }
};
}
