#pragma once
#include "services/agc_sizes.hpp"
#include "services/fallback_libc.hpp"
#include "services/uds_events.hpp"
#include <optional>

namespace ps5::services {
// Only operations that need no host file, scheduler, renderer or TLS state
// may use this bridge. Never retry an operation after the provider ran.
enum class ProgressionTier { local, adapted, offline };
struct ProgressionImport {
    std::string_view module, nid;
    std::optional<UdsOp> event;
    std::optional<size_t> size_query{};
    constexpr ProgressionTier tier() const {
        if (size_query) return ProgressionTier::adapted;
        if (!event) return ProgressionTier::local;
        return *event == UdsOp::stats ? ProgressionTier::adapted : ProgressionTier::offline;
    }
};
inline constexpr auto progression_imports = [] {
    std::array<ProgressionImport, fallback_libc_nids.size() + std::size(uds_events) + agc_sizes.size()> out{};
    size_t index = 0;
    for (auto nid : fallback_libc_nids) out[index++] = {"libc.prx", nid, {}};
    for (auto [nid, op] : uds_events) out[index++] = {uds_module, nid, op};
    for (size_t i = 0; i < agc_sizes.size(); ++i)
        out[index++] = {"libSceAgc.prx", agc_sizes[i].nid, {}, i};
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
