#pragma once

#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"

#include <bit>
#include <cstring>
#include <stdexcept>

namespace ps5::services {
inline constexpr auto pad_init_nid = "hv1luiJrqQM";
inline constexpr auto pad_open_nid = "xk0AcarP3V4";
inline constexpr auto pad_controller_information_nid = "gjP9-KQzoUk";

inline bool pad_init_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libScePad.prx", pad_init_nid);
}

inline bool pad_open_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libScePad.prx", pad_open_nid);
}

inline bool pad_controller_information_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libScePad.prx", pad_controller_information_nid);
}

// One offline controller per session. Signature and success convention:
// boykopovar/AnyPS5@18251e626141b2f8d3b6e8459270738d8a61b1d1,
// core/libs/prx/libScePad/{include/Pad.hpp,Export.cpp}. Unsupported
// lifecycle transitions stop here without claiming platform error codes.
class Pad {
public:
    bool initialized() const { return state_ != State::fresh; }

    uint32_t initialize() {
        if (initialized()) throw std::runtime_error("pad_already_initialized");
        state_ = State::ready;
        return 0;
    }

    // Virtual user 1 owns the only standard port. Handle 1 is local to
    // this model. A non-null optional parameter is never dereferenced.
    uint32_t open(uint64_t user, uint64_t type, uint64_t index, uint64_t param) {
        if (!initialized()) throw std::runtime_error("pad_not_initialized");
        if (user != 1 || type || index || param)
            throw std::runtime_error("unsupported_pad_configuration");
        if (state_ == State::open) throw std::runtime_error("pad_already_open");
        state_ = State::open;
        return primary_handle;
    }

    bool connected(uint64_t handle) const {
        return handle == primary_handle && state_ == State::open;
    }

    // Layout evidence: core/libs/SceTypes.hpp at the revision above,
    // PadControllerInformation. Also in shadps4-emu/shadPS4@547a7f54,
    // src/core/libraries/pad/pad.h. Encode only explicit fields,
    // keeping every reserved byte zero. Virtual capabilities follow the
    // standard local port in Export.cpp and include/PadState.hpp.
    uint32_t controller_information(cpu::GuestMemory& memory, uint64_t handle, uint64_t address) const {
        require_controller(handle);
        std::array<uint8_t, 28> info{};
        constexpr float density = 44.86f;
        constexpr uint16_t width = 1920, height = 1080;
        std::memcpy(info.data(), &density, 4);
        std::memcpy(info.data() + 4, &width, 2);
        std::memcpy(info.data() + 6, &height, 2);
        info[8] = info[9] = 13; // stick dead zones
        info[11] = info[12] = 1; // connection count, connected
        write(memory, address, info);
        return 0;
    }

private:
    static_assert(std::endian::native == std::endian::little && sizeof(float) == 4);

    void require_controller(uint64_t handle) const {
        if (!connected(handle)) throw std::runtime_error("invalid_pad_handle");
    }

    static void write(cpu::GuestMemory& memory, uint64_t address, std::span<const uint8_t> bytes) {
        if (!address || memory.write(address, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("pad_output_unwritable");
    }

    static constexpr uint32_t primary_handle = 1;
    enum class State { fresh, ready, open };
    State state_{State::fresh};
};
}
