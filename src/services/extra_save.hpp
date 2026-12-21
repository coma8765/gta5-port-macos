#pragma once
#include "ps5/cpu.hpp"

#include <array>
#include <cstring>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// ps5rs 6122a08e libSceSaveData and libSceSaveDataDialog. Layouts, return
// codes and transaction IDs from AnyPS5 7251c7a8 SceTypes.hpp and
// libSceSaveData{,Dialog}.native/{Export.cpp,SaveData{,Dialog}.hpp}.
inline constexpr std::array<std::string_view, 5> extra_save_nids{
    "gjRZNnw0JPE", "lJUQuaKqoKY", "sDCBrmc61XU", "ie7qhZ4X0Cc", "S1GkePI17zQ"
};
inline constexpr std::array<std::string_view, 1> extra_dialog_nids{"4tPhsP6FpDI"};

class ExtraSave {
    uint32_t initializations{}, next_transaction{1};
    static constexpr uint32_t parameter = 0x809f0000, not_initialized = 0x809f0001,
                              not_mounted = 0x809f0004, not_found = 0x809f0008;
    template<size_t N>
    static bool read(cpu::GuestMemory& memory, uint64_t address, std::array<uint8_t, N>& data) {
        return address && address <= UINT64_MAX - (N - 1) &&
               memory.read(address, data) == cpu::CopyResult::ok;
    }
    static bool valid_parameters(cpu::GuestMemory& memory, uint64_t address) {
        if (!address) return true;
        std::array<uint8_t, 40> data{};
        uint32_t mode{};
        if (!read(memory, address, data)) return false;
        std::memcpy(&mode, data.data() + 4, sizeof(mode));
        return mode == 0;
    }

public:
    bool is_initialized() const { return initializations != 0; }
    template<class A> void checkpoint(A& ar) { ar(initializations, next_transaction); }
    uint32_t initialize() {
        if (initializations == UINT32_MAX) throw std::runtime_error("save_initialization_limit");
        ++initializations;
        return 0;
    }
    uint32_t terminate() {
        if (!initializations) return not_initialized;
        --initializations;
        return 0;
    }
    uint32_t create(bool live_initialized = false) {
        if (!initializations && !live_initialized) return not_initialized;
        if (next_transaction > INT32_MAX) throw std::runtime_error("save_transaction_limit");
        return next_transaction++;
    }

    // The live caller supplies its existing dialog state. Scoped calls share
    // this object's initialization depth and monotonically allocated IDs.
    uint32_t call(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r,
                  bool live_initialized = false, bool dialog_initialized = false) {
        const auto& [allocate, release, prepare, commit, remove] = extra_save_nids;
        if (nid == extra_dialog_nids.front()) {
            // No modal UI or implicit consent. Check the input prefix through
            // user_data when the save-dialog service has been initialized.
            std::array<uint8_t, 120> data{};
            if (dialog_initialized && !read(memory, r.rdi, data)) return 0x80b8000d;
            return 0x80b80006; // INVALID_STATE
        }
        if (nid == allocate) return create(live_initialized);
        if (nid != release && nid != prepare && nid != commit && nid != remove)
            throw std::runtime_error("unsupported_save_call");
        if (!initializations && !live_initialized) return not_initialized;
        // Upstream IDs have no backing storage. Release cannot publish data.
        if (nid == release) return 0;

        // There is no writable transaction store in the offline profile.
        if (nid == prepare) {
            std::array<uint8_t, 16> point{};
            if (!read(memory, r.rdi, point) || !std::memchr(point.data(), 0, point.size()) ||
                !valid_parameters(memory, r.rsi)) return parameter;
            return not_mounted;
        }
        if (nid == commit) return valid_parameters(memory, r.rdi) ? not_mounted : parameter;

        std::array<uint8_t, 64> request{};
        std::array<uint8_t, 32> name{};
        if (!read(memory, r.rdi, request)) return parameter;
        uint64_t directory{};
        std::memcpy(&directory, request.data() + 16, sizeof(directory));
        if (!read(memory, directory, name) || !std::memchr(name.data(), 0, name.size())) return parameter;
        const std::string_view path(reinterpret_cast<const char*>(name.data()));
        if (path.empty() || path == "." || path == ".." ||
            path.find_first_of("/\\:") != std::string_view::npos) return parameter;
        return not_found;
    }
};
}
