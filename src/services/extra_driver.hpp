#pragma once

#include "services/registration.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// ps5rs 6122a08e data/stubs/by_library/libSceAgcDriver.txt.
// AnyPS5 7251c7a8 libSceAgcDriver/{Resource/src/{Lifecycle,Registration},
// State/src/Status,Unimplemented}.cpp. No output or callback on unavailable paths.
inline constexpr std::string_view submit_acb = "gSRnr79F8tQ", submit_agr = "AhGvpITrf4M",
    submit_multi_acbs = "HF3YllT3mXU", submit_multi_dcbs = "6UzEidRZwkg", submit_agr_multi_dcbs = "+T8Xo6LtFJI";
inline constexpr std::array auxiliary_submit_nids{
    submit_acb, submit_agr, submit_multi_acbs, submit_multi_dcbs, submit_agr_multi_dcbs};
inline constexpr uint32_t compute_queue_begin = 0x20, compute_queue_end = 0x59;

inline constexpr std::array<std::string_view, 14> driver_registration_nids{
    "F0Y42t-3e18", // InitResourceRegistration
    "W5z4eZrjEas", // RegisterResource
    "emP3ckeS2uo", // RegisterGdsResource
    "pWLG7WOpVcw", // UnregisterResource
    "SCoAN5fYlUM", // UnregisterAllResourcesForOwner
    "ZLJk9r2+2Aw", // UnregisterOwnerAndResources
    "LepGrgk77sM", // GetOwnerName
    "M9yBzRKkjPc", // GetResourceName
    "rI9lNAXPMIw", // GetResourceType
    "ls4jfY576lw", // GetResourceUserData
    "VOMSpd9+vxU", // SetResourceUserData
    "NghWEUXp1qM", // GetResourceBaseAddressAndSizeInBytes
    "mXn+K9E-wOA", // GetResourceShaderGuid
    "5l3IfCFJxBs"  // FindResourcesPublic
};
inline constexpr std::array<std::string_view, 5> driver_validation_nids{
    "8F5j7U-Bq6s", // SetValidationErrorOutputFrequency
    "+iAOE3jCnkk", // SetSubmitValidationMode
    "WHIOMbb+iIU", // GetSubmitValidationMode
    "chJWZcNSzjk", // SetSubmitValidationConfig
    "ICaGtkEIXTk"  // GetSubmitValidationConfig
};
inline constexpr std::string_view driver_validation_enabled = "qspAL8bgcBY",
    driver_debug_status = "rJUyMrDdxJg", driver_register_default_owner = "U9ueyEhSkF4",
    driver_register_stream = "3AyTaWcF-H8", driver_unregister_stream = "n5ElQVYsU1A";
inline constexpr auto extra_driver_nids = [] {
    std::array<std::string_view, driver_registration_nids.size() + driver_validation_nids.size() + 5> ids{};
    auto out = std::ranges::copy(driver_registration_nids, ids.begin()).out;
    out = std::ranges::copy(driver_validation_nids, out).out;
    for (auto nid : {driver_validation_enabled, driver_debug_status, driver_register_default_owner,
                     driver_register_stream, driver_unregister_stream})
        *out++ = nid;
    return ids;
}();

// Dispatch is serialized by each session. The guest stream pointer is only
// checked for null, never read or retained. Bit zero is reserved.
class ExtraDriver {
    uint32_t streams_{};
    static constexpr bool valid(uint32_t id) { return id && id < 32; }
public:
    template<class A> void checkpoint(A& ar) { ar(streams_); }
    bool registered(uint32_t id) const { return valid(id) && (streams_ & (1u << id)); }

    uint64_t call(std::string_view nid, cpu::GuestMemory&, const cpu::Registers& r) {
        if (std::ranges::count(driver_registration_nids, nid)) return registration_unavailable;
        if (std::ranges::count(driver_validation_nids, nid)) return 0x8a6c1000u;
        if (nid == driver_validation_enabled || nid == driver_register_default_owner) return 0;
        if (nid == driver_debug_status) return 1;
        if (nid != driver_register_stream && nid != driver_unregister_stream)
            throw std::runtime_error("unsupported_agc_driver_call");
        const uint32_t id = static_cast<uint32_t>(r.rdi);
        if (!valid(id)) return 0x8a6c0033u;
        if (nid == driver_register_stream) {
            if (registered(id)) return 0x8a6c0033u;
            if (!r.rsi) return 0x8a6c0035u;
            streams_ |= 1u << id;
        } else {
            if (!registered(id)) return 0x8a6c003au;
            streams_ &= ~(1u << id);
        }
        return 0;
    }
};
}
