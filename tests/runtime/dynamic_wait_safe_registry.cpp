#include "profile.hpp"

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
    const auto wide = [](const auto& options) {
        for (const auto& dependency : options.native_dependencies)
            if (dependency.dependency == "libc.prx")
                for (const auto& entry : dependency.exports)
                    if (entry.nid == "nJz16JE1txM") return entry.address;
        return uint64_t{};
    };
    if (wide(profile(Through::launch, true, true)) != swprintf_trap ||
        wide(profile(Through::launch, true, false)) || wide(profile(Through::launch, false, true)))
        throw std::runtime_error("swprintf progression registry mismatch");
    if (find(profile(Through::launch, false)) != 0 ||
        find(profile(Through::launch, true)) != user_trap + 224)
        throw std::runtime_error("wait-safe opt-in registry mismatch");
}
