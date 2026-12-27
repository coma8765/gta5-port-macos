#include "provider_catalog.hpp"

#include <algorithm>
#include <stdexcept>

using namespace ps5::runtime;
using namespace ps5::runtime::live_profile;

int main() {
    const auto find = [](const auto& options) {
        for (const auto& dependency : options.native_dependencies)
            if (dependency.dependency == "libSceAgc.prx")
                for (const auto& export_ : dependency.exports)
                    if (export_.nid == std::string(wait_safe_nid)) return export_.address;
        return uint64_t{};
    };
    const auto wide = [](const auto& options, std::string_view nid) {
        for (const auto& dependency : options.native_dependencies)
            if (dependency.dependency == "libc.prx")
                for (const auto& entry : dependency.exports)
                    if (entry.nid == nid) return entry.address;
        return uint64_t{};
    };
    for (auto [nid, trap] : {std::pair{"nJz16JE1txM", swprintf_trap},
                             std::pair{"FM5NPnLqBc8", wcscpy_trap}}) {
        if (wide(provider_catalog({Through::launch, true, true}), nid) != trap ||
            wide(provider_catalog({Through::launch, true, false}), nid) ||
            wide(provider_catalog({Through::launch, false, true}), nid))
            throw std::runtime_error("wide libc progression registry mismatch");
    }
    auto live = provider_catalog({Through::launch, true, true});
    offer_progression(live);
    for (const auto& candidate : ps5::services::progression_imports) {
        size_t count = 0;
        for (const auto& dependency : live.native_dependencies)
            if (dependency.dependency == candidate.module)
                for (const auto& entry : dependency.exports)
                    if (entry.nid == candidate.nid) ++count;
        if (count != 1) throw std::runtime_error("missing or duplicate progression export");
    }
    if (wide(live, "FM5NPnLqBc8") != wcscpy_trap)
        throw std::runtime_error("fallback replaced primary wcscpy");
    if (find(provider_catalog({Through::launch, false})) != 0 ||
        find(provider_catalog({Through::launch, true})) != user_trap + 224)
        throw std::runtime_error("wait-safe opt-in registry mismatch");
}
