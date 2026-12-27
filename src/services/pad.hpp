#pragma once

#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"

#include <bit>
#include <cstring>
#include <functional>
#include <optional>
#include <utility>
#include <stdexcept>

namespace ps5::services {
inline constexpr auto pad_init_nid = "hv1luiJrqQM";
inline constexpr auto pad_open_nid = "xk0AcarP3V4";
inline constexpr auto pad_controller_information_nid = "gjP9-KQzoUk";
inline constexpr auto pad_read_nid = "q1cHNfGycLI";
inline constexpr auto pad_set_light_bar_nid = "RR4novUEENY";
inline constexpr auto pad_reset_light_bar_nid = "DscD1i9HX1w";
inline constexpr auto pad_set_vibration_nid = "yFVnOdGxvZY";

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

inline bool pad_read_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libScePad.prx", pad_read_nid);
}

inline bool pad_set_light_bar_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libScePad.prx", pad_set_light_bar_nid);
}

// shadPS4 547a7f54, pad.cpp, and AnyPS5 libScePad/Export.cpp.
inline bool pad_reset_light_bar_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libScePad.prx", pad_reset_light_bar_nid);
}

inline bool pad_set_vibration_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libScePad.prx", pad_set_vibration_nid);
}

// One offline controller per session. Signature and success convention:
// boykopovar/AnyPS5@18251e626141b2f8d3b6e8459270738d8a61b1d1,
// core/libs/prx/libScePad/{include/Pad.hpp,Export.cpp}. Unsupported
// lifecycle transitions stop here without claiming platform error codes.
class Pad {
public:
    template<class A> void checkpoint(A& ar) {
        if (source_) throw std::runtime_error("checkpoint_external_pad");
        ar(input_, outputs_, state_);
    }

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

    struct Input {
        uint32_t buttons{};
        uint8_t left_x{128}, left_y{128}, right_x{128}, right_y{128}, l2{}, r2{};
        uint64_t timestamp{};
    };

    // Optional session-local source. Only the guest execution thread polls it.
    using Source = std::function<Input()>;
    void bind(Source source) { source_ = std::move(source); }

    // Called synchronously between guest slices. This model samples the
    // most recent input only, without queued transitions or motion sensors.
    void set_input(uint64_t handle, Input input) {
        require_controller(handle);
        input_ = input;
    }

    // Caller-owned observation of successful connected writes. Never serialized.
    struct Delivery {
        uint64_t ordinal{};
        uint32_t directions{};
        bool confirm{};
        bool cancel{};
    };

    // scePadRead returns a record count. The 120-byte PadData layout
    // follows the same two public sources as PadControllerInformation.
    uint32_t read(cpu::GuestMemory& memory, uint64_t handle, uint64_t address, uint64_t count,
                  std::optional<Input>* retry = nullptr, Delivery* delivery = nullptr) const {
        require_controller(handle);
        if (!count || count > 64) throw std::runtime_error("unsupported_pad_count");
        if (!publish_sample(memory, handle, address, false, retry, delivery))
            throw std::runtime_error("pad_output_unwritable");
        return 1;
    }

    // Read and ReadState share the same channel cursor and PadData layout.
    // Only a connected port consumes an input edge.
    bool publish_sample(cpu::GuestMemory& memory, uint64_t handle, uint64_t address, bool state,
                        std::optional<Input>* retry, Delivery* delivery = nullptr) const {
        if (!address || address > UINT64_MAX - 119) return false;
        const bool active = connected(handle);
        // A failed guest copy must not lose a short tap between polls.
        Input input{};
        if (active) {
            if (retry && *retry) input = **retry;
            else input = source_ ? source_() : input_;
        }
        std::array<uint8_t, 120> data{};
        std::memcpy(data.data(), &input.buttons, 4);
        data[4] = input.left_x;
        data[5] = input.left_y;
        data[6] = input.right_x;
        data[7] = input.right_y;
        data[8] = input.l2;
        data[9] = input.r2;
        constexpr float orientation_w = 1.0f;
        std::memcpy(data.data() + 24, &orientation_w, 4);
        if (state) std::memcpy(data.data() + 32, &orientation_w, 4); // acceleration.y in g
        data[76] = active;
        std::memcpy(data.data() + 80, &input.timestamp, 8);
        data[104] = active; // connection count
        const bool written = memory.write(address, data) == cpu::CopyResult::ok;
        if (written && active && delivery) {
            ++delivery->ordinal;
            delivery->directions = input.buttons & 0xf0u;
            delivery->confirm = (input.buttons & 0x4000u) != 0;
            delivery->cancel = (input.buttons & 0x2000u) != 0;
        }
        if (active && retry && source_) {
            if (written) retry->reset();
            else *retry = input;
        }
        return written;
    }

    // Virtual device outputs only. PadLightBarParam in AnyPS5
    // SceTypes.hpp contains RGB. Ignore any trailing host ABI padding.
    struct Outputs {
        std::array<uint8_t, 3> rgb{};
        std::array<uint8_t, 2> motors{}; // large, small
    };

    const Outputs& outputs() const { return outputs_; }

    uint32_t set_light_bar(cpu::GuestMemory& memory, uint64_t handle, uint64_t address) {
        require_controller(handle);
        outputs_.rgb = parameter<3>(memory, address);
        return 0;
    }

    uint32_t reset_light_bar(uint64_t handle) {
        require_controller(handle);
        outputs_.rgb = {};
        return 0;
    }

    uint32_t set_vibration(cpu::GuestMemory& memory, uint64_t handle, uint64_t address) {
        require_controller(handle);
        outputs_.motors = parameter<2>(memory, address);
        return 0;
    }

private:
    template<size_t N>
    static std::array<uint8_t, N> parameter(cpu::GuestMemory& memory, uint64_t address) {
        std::array<uint8_t, N> bytes{};
        if (!address || memory.read(address, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("pad_parameter_unreadable");
        return bytes;
    }

    Source source_;
    Input input_{};
    Outputs outputs_{};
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
