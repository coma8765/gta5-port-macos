#pragma once
#include "scoped_web_models.hpp"
#include "services/scoped_cxx_lifetime.hpp"
#include "services/scoped_json_values.hpp"
#include "services/scoped_libc_runtime.hpp"
#include "services/scoped_media.hpp"
#include "services/scoped_dialogs.hpp"
#include "services/extra_save.hpp"
#include "services/scoped_network.hpp"
#include "services/scoped_optional.hpp"
#include "services/scoped_trophy.hpp"
#include "services/scoped_uds_properties.hpp"

namespace ps5::runtime::live_profile {
enum class ExtendedService { network, media, json, fiber, kernel, libc, web, optional, save, save_dialog, message,
                             plugin_trophy, plugin_uds };
struct ExtendedImport {
    std::string_view module, library, nid;
    ExtendedService service;
    uint32_t gate;
};
inline constexpr auto extended_imports = [] {
    using namespace services;
    using enum ExtendedService;
    std::array<ExtendedImport, 253> calls{};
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
    add("libSceSaveDataDialog.native.prx","libSceSaveDataDialog.native",media_savedialog_nids,save_dialog,ScopedDialogs::save_module_id);
    add("libSceSaveData.native.prx","libSceSaveData_native",media_save_nids,save);
    add("libSceNpAuth.prx","libSceNpAuth",media_auth_nids,media,0x9d);
    add("libSceNpWebApi2.prx","libSceNpWebApi2",media_web_nids,media);
    add("libSceNpTrophy2.prx","libSceNpTrophy2",media_trophy_nids,media,0x110);
    add("libSceNpGameIntent.prx","libSceNpGameIntent",media_intent_nids,media);
    add("libSceNet.prx","libSceNet",scoped_net_extra_nids,network);
    add("libSceHttp2.prx","libSceHttp2",scoped_http2_nids,web);
    add("libSceSsl.prx","libSceSsl",scoped_ssl_nids,web);
    add("libSceRudp.prx","libSceRudp",scoped_rudp_nids,optional,0x21);
    add("libSceSaveData.native.prx","libSceSaveData_native",scoped_save_plugin_nids,save);
    add("libSceSaveDataDialog.native.prx","libSceSaveDataDialog.native",scoped_save_dialog_extra_nids,
        save_dialog,ScopedDialogs::save_module_id);
    add("libSceMsgDialog.native.prx","libSceMsgDialog.native",scoped_msg_extra_nids,message);
    add("libSceNpTrophy2.prx","libSceNpTrophy2",scoped_plugin_trophy_nids,plugin_trophy,0x110);
    add("libSceNpUniversalDataSystem.prx","libSceNpUniversalDataSystem",scoped_plugin_uds_nids,plugin_uds);
    if (i != calls.size()) throw "incomplete scoped catalog";
    return calls;
}();
// Reserve the last 256 two-byte slots after the batched services. Both
// tables have a compile-time bound, independent of the web model count.
inline constexpr auto extended_first = traps + 3*page + 0xe00;
inline constexpr auto extended_end = extended_first + 2*extended_imports.size();
static_assert(extended_end <= traps + 4*page);
inline constexpr bool has_guest_throw(const loader::Plan* plan) {
    return plan && std::ranges::any_of(plan->bindings, [](const auto& b) {
        return b.decision == loader::BindingDecision::bound && !b.deferred && b.selected &&
               b.selected->source == loader::ProviderSource::runtime && b.value == b.selected->address &&
               b.required.module == "libc.prx" && b.required.kind == loader::SymbolKind::function &&
               b.symbol.starts_with(services::scoped_catch_nids.front()) &&
               (b.symbol.size() == 11 || b.symbol[11] == '#');
    });
}
// The scoped runtime cannot return guest vtables or throw host C++ errors.
// Keep these diagnostics as non-returning traps even on a direct guest call.
inline constexpr bool extended_terminal(uint64_t pc, const loader::Plan* plan = nullptr) {
    if (pc < extended_first || pc >= extended_end || (pc & 1)) return false;
    const auto& call = extended_imports[(pc-extended_first)/2];
    if (call.service != ExtendedService::libc) return false;
    // A lone begin_catch cannot receive an exception from this profile.
    // Keep the original terminal trap unless throw is bound in the plan.
    if (call.nid == "3cUUypQzMiI")
        return !has_guest_throw(plan);
    constexpr std::array<std::string_view,4> stops{
        "hEQ2Yi4PJXA", "P8F2oavZXtY", "bRujIheWlB0", "V23qt24VPVs"};
    return std::ranges::count(stops, call.nid) != 0;
}
inline const ExtendedImport& extended_import(uint64_t pc, std::string_view module, std::string_view nid) {
    if (pc < extended_first || pc >= extended_end || (pc & 1))
        throw std::runtime_error("invalid_extended_slot");
    const auto& call = extended_imports[(pc-extended_first)/2];
    if (module != call.module || nid != call.nid) throw std::runtime_error("invalid_extended_binding");
    return call;
}
}
