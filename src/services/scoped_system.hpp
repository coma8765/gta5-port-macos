#pragma once

#include "services/scoped_system_extra.hpp"

namespace ps5::services {
// ps5rs 6122a08e libSceSystemService.txt. Parameter ABI and the special
// LoadExec exit path follow AnyPS5 7251c7a8 libSceSystemService/Export.cpp.
inline constexpr std::array<std::string_view, 5> scoped_platform_nids{
    "SsC-m-S9JTA", "x1UB9bwDSOw", "9kPCz7Or+1Y", "3s8cHiCBKBE", "JoBqSQt1yyA"
};

struct ScopedPlatform {
    bool music_disabled{};
    uint64_t abnormal_reports{};
    template<class A> void checkpoint(A& ar) { ar(music_disabled, abnormal_reports); }

    uint32_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        constexpr uint32_t parameter = 0x80a10003;
        const auto& [name, disable, enable, report, load] = scoped_platform_nids;
        if (nid == name) {
            if (uint32_t(r.rdi) != 6 || !r.rsi || r.rdx < 65 || r.rsi > UINT64_MAX - (r.rdx - 1))
                return parameter;
            // Bulk fill validates the entire output before changing any byte.
            constexpr std::array<uint8_t, 3> system_name{'P', 'S', '5'};
            if (memory.fill(r.rsi, 0, r.rdx) != cpu::CopyResult::ok ||
                memory.write(r.rsi, system_name) != cpu::CopyResult::ok) return parameter;
            return 0;
        }
        if (nid == disable || nid == enable) {
            music_disabled = nid == disable;
            return 0;
        }
        if (nid == report) {
            // Record the event locally. The optional opaque payload never
            // leaves the guest and is not needed to count notifications.
            ++abnormal_reports;
            return 0;
        }
        if (nid != load) throw std::runtime_error("unsupported_platform_call");
        // LoadExec("exit", ...) terminates without guest exit handlers.
        // Never resolve another guest executable against the host filesystem.
        std::array<char, 1024> path{};
        for (size_t i = 0; i < path.size(); ++i) {
            if (r.rdi > UINT64_MAX - i || !scoped_io::get(memory, r.rdi + i, path[i])) return parameter;
            if (path[i]) continue;
            if (!i) return parameter;
            if (std::string_view(path.data(), i) == "exit") throw std::runtime_error("scoped_exit");
            throw std::runtime_error("unsupported_scoped_load_exec");
        }
        return parameter;
    }
};
}
