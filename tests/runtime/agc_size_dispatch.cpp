#include "provider_catalog.hpp"
#include "runtime/dynamic_import.hpp"

#include <stdexcept>

using namespace ps5;
using namespace ps5::runtime;
using namespace ps5::runtime::live_profile;

namespace {
uint64_t address(const loader::LinkOptions& options, std::string_view nid) {
    uint64_t result{};
    for (const auto& dep : options.native_dependencies) {
        if (dep.dependency != "libSceAgc.prx") continue;
        for (const auto& e : dep.exports) {
            if (e.nid != nid) continue;
            if (result || e.kind != loader::SymbolKind::function)
                throw std::runtime_error("duplicate or non-function size export");
            result = e.address;
        }
    }
    return result;
}

void reject(const loader::Binding& b, uint64_t pc) {
    if (services::agc_size_query(b, pc) || dynamic_import(b, pc).matches)
        throw std::runtime_error("accepted invalid AGC size binding");
}
}

int main() {
    const auto live = provider_catalog({Through::launch, true, true});
    const auto scoped = provider_catalog(session_providers(nullptr));
    const auto disabled = provider_catalog({Through::launch, true, false});
    for (size_t i = 0; i < services::agc_sizes.size(); ++i) {
        const auto nid = services::agc_sizes[i].nid;
        const auto pc = address(live, nid);
        if (!pc || address(scoped, nid) != pc || address(disabled, nid))
            throw std::runtime_error("inconsistent AGC size profiles");
        loader::Binding b;
        b.symbol = std::string(nid) + "#B#C";
        b.type = 7;
        b.value = pc;
        b.required = {"libSceAgc.prx", 0x209, "257/1", loader::SymbolKind::function, b.symbol};
        b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, pc};
        b.decision = loader::BindingDecision::bound;
        const auto cached = dynamic_import(b, pc);
        if (!cached.matches || cached.service != Service::progression_fallback ||
            services::progression_imports.at(cached.operation).size_query != i ||
            services::agc_size_query(b, pc) != i)
            throw std::runtime_error("incorrect size dispatch");
        auto wrong = b;
        wrong.required.module = "libc.prx";
        reject(wrong, pc);
        wrong = b;
        wrong.deferred = true;
        reject(wrong, pc);
        for (auto other : {pc + 1, pc + 2}) {
            wrong = b;
            wrong.value = wrong.selected->address = other;
            reject(wrong, other);
        }
    }
}
