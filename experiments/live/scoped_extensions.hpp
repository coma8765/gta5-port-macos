#pragma once
#include "scoped_web_models.hpp"
#include "services/scoped_json_values.hpp"
#include "services/scoped_libc_runtime.hpp"
#include "services/scoped_media.hpp"
#include "services/scoped_network.hpp"

namespace ps5::runtime::live_profile {
enum class ExtendedService { network, media, json, fiber, kernel, libc, shader_fusion };
struct ExtendedImport {
    std::string_view module, library, nid;
    ExtendedService service;
    uint32_t gate;
};
inline constexpr auto extended_imports = [] {
    using namespace services;
    using enum ExtendedService;
    std::array<ExtendedImport, 162> calls{};
    size_t i = 0;
    auto add = [&](std::string_view module, std::string_view library, const auto& ids,
                   ExtendedService service, uint32_t gate = 0) {
        for (auto id : ids) calls.at(i++) = {module,library,id,service,gate};
    };
    add("libSceJson2.prx","libSceJson2",json_value_nids,json);
    add("libkernel.prx","libScePosix",network_posix_nids,network);
    add("libSceNet.prx","libSceNet",network_net_nids,network);
    add("libSceNetCtl.prx","libSceNetCtl",network_ctl_nids,network);
    add("libSceHttp.prx","libSceHttp",network_http_nids,network);
    add("libSceFiber.prx","libSceFiber",fiber_extra_nids,fiber,0x06);
    add("libkernel.prx","libkernel",system_extra_nids,kernel);
    add("libc.prx","libc",libc_runtime_nids,libc);
    add("libSceAcm.prx","libSceAcm",media_acm_nids,media,0x10b);
    add("libSceAjm.native.prx","libSceAjm",media_ajm_nids,media);
    add("libSceNgs2.prx","libSceNgs2",media_ngs_nids,media,0x0b);
    add("libSceSaveDataDialog.native.prx","libSceSaveDataDialog.native",media_savedialog_nids,media,0xa0);
    add("libSceSaveData.native.prx","libSceSaveData_native",media_save_nids,media);
    add("libSceNpAuth.prx","libSceNpAuth",media_auth_nids,media,0x9d);
    add("libSceNpWebApi2.prx","libSceNpWebApi2",media_web_nids,media);
    add("libSceNpTrophy2.prx","libSceNpTrophy2",media_trophy_nids,media,0x110);
    add("libSceNpGameIntent.prx","libSceNpGameIntent",media_intent_nids,media);
    // AnyPS5 Misc/src/ShaderFusion.cpp, sceAgcFuseShaderHalves_nid_postfix.
    calls.at(i++) = {"libSceAgc.prx","libSceAgc","nApJjpKNBl4",shader_fusion,0};
    if (i != calls.size()) throw "incomplete scoped catalog";
    return calls;
}();
inline constexpr auto extended_end = web_model_end + 2*extended_imports.size();
static_assert(extended_end <= traps + 3*page);
// The scoped runtime cannot return guest vtables or enter the C++ unwinder.
// Keep these diagnostics as non-returning traps even on a direct guest call.
inline constexpr bool extended_terminal(uint64_t pc) {
    if (pc < web_model_end || pc >= extended_end || (pc & 1)) return false;
    const auto& call = extended_imports[(pc-web_model_end)/2];
    if (call.service != ExtendedService::libc) return false;
    constexpr std::array<std::string_view,5> stops{
        "hEQ2Yi4PJXA", "P8F2oavZXtY", "bRujIheWlB0", "V23qt24VPVs", "3cUUypQzMiI"};
    return std::ranges::count(stops, call.nid) != 0;
}
inline const ExtendedImport& extended_import(uint64_t pc, std::string_view module, std::string_view nid) {
    if (pc < web_model_end || pc >= extended_end || (pc & 1))
        throw std::runtime_error("invalid_extended_slot");
    const auto& call = extended_imports[(pc-web_model_end)/2];
    if (module != call.module || nid != call.nid) throw std::runtime_error("invalid_extended_binding");
    return call;
}
}
