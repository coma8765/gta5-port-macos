#pragma once

#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"

#include <bit>
#include <optional>

namespace ps5::services {
inline constexpr auto user_service_initialize_nid = "j3YMu1MVNNo";

inline constexpr auto initial_user_nid = "CdWp0oHWGr0";
inline constexpr auto login_user_id_list_nid = "fPhymKNvK-A";

inline bool user_service_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceUserService.prx", user_service_initialize_nid);
}

inline bool initial_user_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceUserService.prx", initial_user_nid);
}

inline bool login_user_id_list_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceUserService.prx", login_user_id_list_nid);
}

// Only the observed four-byte initialization record is supported. The
// priority belongs to the guest session and never changes host scheduling.
class UserService {
    struct State {
        uint32_t priority;
        int32_t user; // Session-local offline profile. No host account is queried.
    };
    std::optional<State> state_;

    int32_t logged_in_user() const {
        if (!state_) throw std::runtime_error("user_service_not_initialized");
        return state_->user;
    }

public:
    std::optional<uint32_t> priority() const {
        if (!state_) return std::nullopt;
        return state_->priority;
    }

    std::optional<int32_t> initial_user() const {
        if (!state_) return std::nullopt;
        return state_->user;
    }

    uint32_t initialize(cpu::GuestMemory& memory, uint64_t address) {
        if (state_) throw std::runtime_error("user_service_already_initialized");
        std::array<uint8_t, 4> bytes{};
        if (!address || memory.read(address, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("user_service_unreadable");
        static_assert(std::endian::native == std::endian::little);
        auto priority = std::bit_cast<uint32_t>(bytes);
        if (priority != 700) throw std::runtime_error("unsupported_user_service_priority");
        state_ = State{priority, 1};
        return 0;
    }

    // PS5 caller signatures and unused login slots:
    // https://github.com/heydemoura/PS5_Longshot/blob/ff8272071c04dc8789a574981c9a8be599a7d4e3/host/ps5/platform.c
    // Initial-user success after initialization:
    // https://github.com/project-oops/obSCEne/blob/de5efc406319ade18df00654025494804405a7fb/reports/hardware/report-20261018-gt-census.log#L1535-L1537
    uint32_t get_initial_user(cpu::GuestMemory& memory, uint64_t output) const {
        auto bytes = std::bit_cast<std::array<uint8_t, 4>>(logged_in_user());
        if (!output || memory.write(output, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("initial_user_write_denied");
        return 0;
    }

    uint32_t get_login_user_id_list(cpu::GuestMemory& memory, uint64_t output) const {
        std::array<int32_t, 4> users{logged_in_user(), -1, -1, -1};
        auto bytes = std::bit_cast<std::array<uint8_t, 16>>(users);
        if (!output || memory.write(output, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("login_user_id_list_write_denied");
        return 0;
    }
};
}
