#pragma once
#include "scoped_fallback.hpp"
#include "services/scoped_web_ptr.hpp"
#include "services/scoped_web_owned.hpp"
#include "services/scoped_web_params.hpp"
#include "services/scoped_web_members.hpp"
#include "services/scoped_web_setters.hpp"
#include "services/scoped_web_extras.hpp"
#include "services/scoped_web_offline.hpp"

namespace ps5::runtime::live_profile {
inline constexpr std::string_view web_model_module = "libSceNpCppWebApi.prx";
struct WebMethod {
    std::string_view nid;
    uint64_t (*invoke)(std::string_view, cpu::GuestMemory&, const cpu::Registers&);
};

// Keep all specializations in stable order, regardless of which ones the
// executable imports. The callback trampoline page must remain separate.
inline constexpr auto web_methods = [] {
    using namespace services;
    std::array<WebMethod, web_ptr_a_nids.size() + web_ptr_b_nids.size() +
        web_transaction_nids.size() + web_parameter_nids.size() +
        web_member_nids.size() + web_address_nids.size() + web_setter_nids.size() +
        web_extra_nids.size() + web_query_nids.size() +
        web_constant_nids.size() + web_noop_nids.size() + web_owned_nids.size()> methods{};
    size_t i = 0;
    auto append = [&](const auto& group, auto handler) {
        for (auto nid : group) methods[i++] = {nid, handler};
    };
    append(web_ptr_a_nids, scoped_web_ptr);
    append(web_ptr_b_nids, scoped_web_ptr);
    append(web_transaction_nids, scoped_web_params);
    append(web_parameter_nids, scoped_web_params);
    append(web_member_nids, scoped_web_members);
    append(web_address_nids, scoped_web_members);
    append(web_setter_nids, scoped_web_setters);
    append(web_extra_nids, scoped_web_extras);
    append(web_query_nids, scoped_web_offline<c_locale + 1>);
    append(web_constant_nids, scoped_web_offline<c_locale + 1>);
    append(web_noop_nids, scoped_web_offline<c_locale + 1>);
    append(web_owned_nids, scoped_web_owned);
    return methods;
}();
inline constexpr auto web_model_first = fallback_end;
inline constexpr auto web_model_end = web_model_first + 2 * web_methods.size();
static_assert(web_model_end <= traps + 3 * page);

inline const WebMethod& web_method(uint64_t pc, std::string_view module, std::string_view nid) {
    if (module != web_model_module || pc < web_model_first || pc >= web_model_end ||
        (pc & 1) || web_methods[(pc - web_model_first) / 2].nid != nid)
        throw std::runtime_error("invalid_web_model_binding");
    return web_methods[(pc - web_model_first) / 2];
}
}
