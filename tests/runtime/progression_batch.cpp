#include "live_reuse.hpp"
#include "provider_catalog.hpp"
#include "runtime/dynamic_import.hpp"
#include <charconv>
#include <iostream>

using namespace ps5;
using namespace ps5::runtime;
using namespace ps5::runtime::live_profile;

namespace {
void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

uint64_t find_offer(const loader::LinkOptions& catalog, const services::ProgressionImport& entry) {
    uint64_t pc = 0;
    for (const auto& dep : catalog.native_dependencies) {
        if (dep.dependency != entry.module) continue;
        for (const auto& e : dep.exports) {
            if (e.nid != entry.nid) continue;
            check(!pc && e.kind == loader::SymbolKind::function, "duplicate or invalid import");
            pc = e.address;
        }
    }
    return pc;
}

void check_route(size_t index, const loader::LinkOptions& live, const loader::LinkOptions& scoped) {
    const auto& entry = services::progression_imports.at(index);
    const auto pc = find_offer(live, entry);
    const auto other = find_offer(scoped, entry);
    check(pc == progression_base + 2 * index, "missing live provider");
    // The interactive providers below do not share state with scoped launch.
    constexpr std::string_view live_only[]{
        "-QgqOT5u2Vk", "W0j6vCxh9Pc", // _Assert and _Throw_Cpp_error
        "L7f7zYwBvZA", // _Thrd_detach
        "6nths4DHNrs", "AAeX-U5-P3M", "vieBRwlh1Lw", // AGC helpers
        services::submit_multi_acbs, services::submit_multi_dcbs, services::submit_agr_multi_dcbs,
    };
    constexpr std::string_view existing_slots[]{
        "5Lf51jvohTQ", // _Mtx_destroy
        services::submit_acb, services::submit_agr,
        "Ou3iL1abvng", "qYhnoevd9bI", "bRujIheWlB0", "XKRegsFpEpk", "uMei1W9uyNo",
        services::extra_save_nids.front(),
    };
    if (std::ranges::count(live_only, entry.nid))
        check(!other, "unexpected scoped provider");
    else if (entry.group == services::ProviderGroup::reuse || std::ranges::count(existing_slots, entry.nid))
        check(other && other != pc, "lost scoped provider priority");
    else
        check(other == pc, "missing shared provider");
    loader::Binding b;
    b.symbol = std::string(entry.nid) + "#A#B";
    b.type = 7;
    b.value = pc;
    b.required = {std::string(entry.module), 0x209, "257/1", loader::SymbolKind::function, b.symbol};
    b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, pc};
    b.decision = loader::BindingDecision::bound;
    const auto cached = dynamic_import(b, pc);
    check(cached.matches && cached.service == Service::progression_fallback &&
          cached.operation == index && services::progression_index(b, pc) == index, "wrong dispatch");
    auto wrong = b;
    wrong.required.abi = 0;
    check(!services::progression_index(wrong, pc), "wrong ABI");
    wrong = b;
    wrong.value = wrong.selected->address = pc + 2;
    check(!services::progression_index(wrong, pc + 2), "wrong slot");
    wrong = b;
    wrong.selected->identity.module = "other.prx";
    check(!services::progression_index(wrong, pc), "wrong provider");
}
}

int main(int argc, char** argv) {
    unsigned batch{};
    if (argc != 2 || std::from_chars(argv[1], argv[1]+std::char_traits<char>::length(argv[1]), batch).ec != std::errc{})
        return 2;
    auto live = provider_catalog(realtime_providers);
    auto scoped = provider_catalog(session_providers(nullptr));
    offer_progression(live);
    offer_progression(scoped, true);
    // First 20 size queries predate this expansion. Skip the older libc/UDS
    // entries and test all following offers in independent blocks of 20.
    constexpr size_t first = services::fallback_libc_nids.size() + std::size(services::uds_events) + 20;
    const auto begin = first + size_t(batch)*20;
    const auto end = std::min(begin + 20, services::progression_imports.size());
    check(begin < end, "empty batch");
    for (size_t i = begin; i < end; ++i) {
        try { check_route(i, live, scoped); }
        catch (...) {
            std::cerr << services::progression_imports[i].nid << '\n';
            throw;
        }
    }
    std::cout << end - begin << " provider pairs verified\n";
}
