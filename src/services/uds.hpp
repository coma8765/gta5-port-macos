#pragma once

#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>

namespace ps5::services {
// DNNDHH/PS5-3.20_Libs@b2a77c09cd71c01f34c790cfbe98c751a13262ad
// libSceNpUniversalDataSystem.c:638,602,606,683.
inline constexpr auto uds_initialize_nid = "sjaobBgqeB4";
inline constexpr auto uds_create_context_nid = "5zBnau1uIEo";
inline constexpr auto uds_create_handle_nid = "hT0IAEvN+M0";
inline constexpr auto uds_register_context_nid = "tpFJ8LIKvPw";

inline bool uds_initialize_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceNpUniversalDataSystem.prx", uds_initialize_nid);
}

inline bool uds_create_context_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceNpUniversalDataSystem.prx", uds_create_context_nid);
}

inline bool uds_create_handle_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceNpUniversalDataSystem.prx", uds_create_handle_nid);
}

inline bool uds_register_context_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceNpUniversalDataSystem.prx", uds_register_context_nid);
}

// One offline user and one registration per session. The caller gates public
// module 261. This model has no event delivery, persistence or network access.
// ABI evidence from boykopovar/AnyPS5 at 18251e626141b2f8d3b6e8459270738d8a61b1d1:
// core/libs/SceTypes.hpp:1569, core/libs/prx/libSceSysmodule/ModuleTable.hpp:146,
// libSceNpUniversalDataSystem/include/Api.hpp:25-27,59-62 and src/System.cpp:23-43.
class Uds {
public:
    template<class A> void checkpoint(A& ar) {
        bool present = initialized();
        ar(present);
        if (ar.loading()) state_ = present ? std::make_unique<State>() : nullptr;
        if (present) ar(*state_);
    }

    // src/NpUniversalDataSystem.hpp:29-30 and src/{Context,Handle}.cpp.
    // Context and request handles occupy separate int32 namespaces.
    static constexpr uint32_t context_id = 1, handle_id = 1;
    static constexpr size_t pool_size = 16384;

    bool initialized() const { return state_ != nullptr; }
    bool context_created() const { return state_ && state_->context.has_value(); }
    bool handle_created() const { return state_ && state_->handle.has_value(); }
    bool registered() const { return handle_created() && state_->handle->context.has_value(); }

    void release(bool context, uint32_t id) {
        if (context && context_created() && id == state_->context->id) {
            state_->context.reset();
            if (handle_created()) state_->handle->context.reset();
        } else if (!context && handle_created() && id == state_->handle->id) {
            state_->handle.reset();
        }
    }

    enum class PoolPolicy { profiled, offline };
    uint32_t initialize(cpu::GuestMemory& memory, uint64_t parameter,
                        PoolPolicy policy = PoolPolicy::profiled) {
        if (initialized()) throw std::runtime_error("uds_already_initialized");
        std::array<uint8_t, 16> bytes{};
        if (!parameter || memory.read(parameter, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("uds_parameters_unreadable");
        static_assert(std::endian::native == std::endian::little);
        using Parameters = std::array<uint64_t, 2>;
        // AnyPS5 7251c7a8 libSceNpUniversalDataSystem/src/System.cpp
        // accepts any nonzero pool hint. Offline state retains fixed local
        // storage and never scales the host allocation to a guest value.
        const auto [size, hint] = std::bit_cast<Parameters>(bytes);
        if (size != bytes.size() || !hint || (policy == PoolPolicy::profiled && hint != pool_size))
            throw std::runtime_error("unsupported_uds_parameters");
        state_ = std::make_unique<State>();
        return 0;
    }

    enum class ContextPolicy { profiled, scoped };
    uint32_t create_context(cpu::GuestMemory& memory, uint64_t output, uint64_t user,
                            uint64_t label, uint64_t options, ContextPolicy policy = ContextPolicy::profiled) {
        if (!initialized()) throw std::runtime_error("uds_not_initialized");
        if (context_created()) throw std::runtime_error("uds_context_exists");
        // AnyPS5 7251c7a8 Context.cpp stores the caller's int user and
        // uint32_t service label. Neither context operation consumes options.
        if (policy == ContextPolicy::profiled && (user != 1 || label || options))
            throw std::runtime_error("unsupported_uds_context");
        write_id(memory, output, context_id);
        state_->context = Context{context_id, static_cast<uint32_t>(user), static_cast<uint32_t>(label)};
        return 0;
    }

    uint32_t create_handle(cpu::GuestMemory& memory, uint64_t output) {
        if (!initialized()) throw std::runtime_error("uds_not_initialized");
        if (handle_created()) throw std::runtime_error("uds_handle_exists");
        write_id(memory, output, handle_id);
        state_->handle = Handle{handle_id, std::nullopt};
        return 0;
    }

    // The public emulator's src/Context.cpp:65-67 only reports success.
    // Model the local association explicitly. No online status is inferred.
    uint32_t register_context(uint64_t context, uint64_t handle, uint64_t options,
                              ContextPolicy policy = ContextPolicy::profiled) {
        if (!context_created() || !handle_created() || context != state_->context->id ||
            handle != state_->handle->id || (policy == ContextPolicy::profiled && options))
            throw std::runtime_error("invalid_uds_registration");
        if (registered()) throw std::runtime_error("uds_already_registered");
        state_->handle->context = state_->context->id;
        return 0;
    }

private:
    struct Context {
        uint32_t id, user, label;
    };
    struct Handle {
        uint32_t id;
        std::optional<uint32_t> context;
    };
    struct State {
        std::array<uint8_t, pool_size> pool{};
        std::optional<Context> context;
        std::optional<Handle> handle;
    };
    std::unique_ptr<State> state_;

    static void write_id(cpu::GuestMemory& memory, uint64_t output, uint32_t id) {
        const auto bytes = std::bit_cast<std::array<uint8_t, 4>>(id);
        if (!output || memory.write(output, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("uds_output_unwritable");
    }
};
}
