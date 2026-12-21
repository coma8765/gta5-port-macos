#pragma once

#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"

namespace ps5::services {
// https://github.com/claimore22/ps5rs/blob/6122a08e05bebf74f997358fa6ed3138e11fedeb/data/stubs/by_library/libSceSystemService.txt#L14-L21
inline constexpr auto system_status_nid = "rPo6tV8D9bM";
inline constexpr auto hide_splash_nid = "Vo5V8KAwCmk";

inline bool system_status_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceSystemService.prx", system_status_nid);
}

inline bool hide_splash_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceSystemService.prx", hide_splash_nid);
}

// zecoxao/sce_symbols, aerolib.csv at 2883963a0a514ba6e77407a08ef4730a65e88254
inline constexpr auto system_param_nid = "fZo48un7LK4";
inline bool system_param_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceSystemService.prx", system_param_nid);
}

class SystemStatus {
    bool hidden_{};

public:
    template<class A> void checkpoint(A& ar) { ar(hidden_); }

    // sceSystemServiceParamGetInt(int, int*). Offline locale is US English.
    // https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain/blob/master/include/orbis/_types/sys_service.h
    uint32_t language(cpu::GuestMemory& memory, uint64_t id, uint64_t output) const {
        if (id != 1) throw std::runtime_error("unsupported_system_param");
        if (!output || output % 4 ||
            memory.write(output, std::array<uint8_t, 4>{1}) != cpu::CopyResult::ok)
            throw std::runtime_error("system_param_unwritable");
        return 0;
    }

    // sceSystemServiceGetStatus: foreground offline session, no queued events
    // (int32 at +0), overlays or background flags. Hardware wrote exactly
    // 136 zero bytes including reserved space and padding, returning zero.
    // https://github.com/project-oops/obSCEne/blob/de5efc406319ade18df00654025494804405a7fb/reports/hardware/report-20261013-172400.log#L25783-L25802
    // https://github.com/boykopovar/AnyPS5/blob/7251c7a862859da6026950850db2287ae027ba14/core/libs/SceTypes.hpp#L2196-L2202
    uint32_t get(cpu::GuestMemory& memory, uint64_t output) const {
        if (!output || output % 4 || memory.write(output, std::array<uint8_t, 136>{}) != cpu::CopyResult::ok)
            throw std::runtime_error("system_status_unwritable");
        return 0;
    }

    // int sceSystemServiceHideSplashScreen(void). Model the session's
    // splash release only. Zero follows the public implementation. This
    // does not submit a frame or establish that anything was presented.
    // https://github.com/ps5-payload-dev/SDL/blob/ee4c47dc0d617b3bc8f35108f9956baf228a1322/src/video/ps5/SDL_ps5video.h#L52
    // https://github.com/boykopovar/AnyPS5/blob/7251c7a862859da6026950850db2287ae027ba14/core/libs/prx/libSceSystemService/Export.cpp#L589-L591
    // https://github.com/boykopovar/AnyPS5/blob/7251c7a862859da6026950850db2287ae027ba14/core/libs/prx/libSceSystemService/SystemService.hpp#L16
    uint32_t hide_splash() {
        hidden_ = true;
        return 0;
    }

    bool splash_hidden() const { return hidden_; }
};
}
