#pragma once
#include "services/agc_sizes.hpp"
#include "services/terminal.hpp"
#include "services/fallback_libc.hpp"
#include "services/uds_events.hpp"
#include "services/live_reuse.hpp"
#include "services/file_imports.hpp"
#include "services/extra_driver.hpp"
#include "services/extra_libc.hpp"
#include "services/extra_save.hpp"
#include "services/game_intent.hpp"
#include "services/gs_queries.hpp"
#include "runtime/extra_agc.hpp"
#include <optional>

namespace ps5::services {
// Select once at link time. Never retry an operation after the provider ran.
enum class ProviderGroup { basic, reuse, driver, agc, libc, save, intent, gs, workers, submit, terminal };
enum class ProgressionTier { local, adapted, offline };
struct ProgressionImport {
    std::string_view module, nid;
    std::optional<UdsOp> event;
    std::optional<size_t> size_query{};
    ProviderGroup group{ProviderGroup::basic};
    constexpr bool interactive_only() const {
        using G = ProviderGroup;
        return group == G::reuse || group == G::workers || group == G::terminal || group == G::submit;
    }
    constexpr ProgressionTier tier() const {
        if (group == ProviderGroup::reuse) return ProgressionTier::local;
        if (group == ProviderGroup::save || group == ProviderGroup::intent) return ProgressionTier::offline;
        if (group != ProviderGroup::basic) return ProgressionTier::adapted;
        if (size_query) return ProgressionTier::adapted;
        if (!event) return ProgressionTier::local;
        return *event == UdsOp::stats ? ProgressionTier::adapted : ProgressionTier::offline;
    }
};
inline constexpr std::array<std::string_view, 2> worker_nids{"5Lf51jvohTQ", "L7f7zYwBvZA"};
// AnyPS5 7251c7a8 Threads.cpp. The C11 interface collapses all
// scheduler errors to _Thrd_error, unlike the POSIX entry point.
inline constexpr uint32_t thrd_detach_result(uint32_t status) { return status ? 4u : 0u; }

// Existing reuse slots are part of the trap layout. Append only the file
// imports without a slot, leaving every pre-existing PC unchanged.
constexpr void additional_file_imports(auto emit) {
    for (const auto& [module, nids] : file_groups)
        for (auto nid : nids) {
            bool present = false;
            for (const auto& entry : live_reuse)
                if (entry.module == module && entry.nid == nid) { present = true; break; }
            if (!present) emit(module, nid);
        }
}

inline constexpr auto progression_imports = [] {
    constexpr size_t extra_files = [] {
        size_t count = 0;
        additional_file_imports([&](auto, auto) { ++count; });
        return count;
    }();
    std::array<ProgressionImport, extra_files + worker_nids.size() + std::size(terminal_imports) +
        fallback_libc_nids.size() + std::size(uds_events) + agc_sizes.size() +
        std::size(live_reuse) + extra_driver_nids.size() + runtime::extra_agc_nids.size() +
        extra_libc_nids.size() + extra_kernel_nids.size() + extra_save_nids.size() +
        extra_dialog_nids.size() + extra_intent_nids.size() + gs_query_nids.size() + auxiliary_submit_nids.size()> out{};
    size_t index = 0;
    for (auto nid : fallback_libc_nids) out[index++] = {"libc.prx", nid, {}};
    for (auto [nid, op] : uds_events) out[index++] = {uds_module, nid, op};
    for (size_t i = 0; i < agc_sizes.size(); ++i)
        out[index++] = {"libSceAgc.prx", agc_sizes[i].nid, {}, i};
    for (auto [module, nid] : live_reuse) out[index++] = {module, nid, {}, {}, ProviderGroup::reuse};
    auto add = [&](std::string_view module, const auto& nids, ProviderGroup group) {
        for (auto nid : nids) out[index++] = {module, nid, {}, {}, group};
    };
    add("libSceAgcDriver.prx", extra_driver_nids, ProviderGroup::driver);
    add("libSceAgc.prx", runtime::extra_agc_nids, ProviderGroup::agc);
    add("libc.prx", extra_libc_nids, ProviderGroup::libc);
    add("libkernel.prx", extra_kernel_nids, ProviderGroup::libc);
    add("libSceSaveData.native.prx", extra_save_nids, ProviderGroup::save);
    add("libSceSaveDataDialog.native.prx", extra_dialog_nids, ProviderGroup::save);
    add("libSceNpGameIntent.prx", extra_intent_nids, ProviderGroup::intent);
    add("libSceAgc.prx", gs_query_nids, ProviderGroup::gs);
    for (const auto& entry : terminal_imports)
        out[index++] = {entry.module, entry.nid, {}, {}, ProviderGroup::terminal};
    add("libSceAgcDriver.prx", auxiliary_submit_nids, ProviderGroup::submit);
    add("libc.prx", worker_nids, ProviderGroup::workers);
    additional_file_imports([&](auto module, auto nid) {
        out[index++] = {module, nid, {}, {}, ProviderGroup::reuse};
    });
    return out;
}();
inline constexpr uint64_t progression_base = 0x70000800;
inline bool progression_binding(const loader::Binding& b, uint64_t pc, size_t index) {
    const auto& entry = progression_imports.at(index);
    return pc == progression_base + 2 * index && runtime_function_binding(b, pc, entry.module, entry.nid);
}

inline std::optional<size_t> progression_index(const loader::Binding& b, uint64_t pc) {
    if (pc < progression_base) return {};
    const auto index = (pc - progression_base) / 2;
    if (index >= progression_imports.size() || !progression_binding(b, pc, index)) return {};
    return index;
}

inline std::optional<size_t> agc_size_query(const loader::Binding& b, uint64_t pc) {
    if (const auto index = progression_index(b, pc))
        return progression_imports[*index].size_query;
    return {};
}
}
