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
    if (entry.interactive_only() || entry.nid == services::extra_save_nids.front())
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
    // Scoped calls use importer-local indices after catalog qualification.
    // The staged lookup must retain its stricter uppercase PLT contract.
    b.target = 0x2000;
    if (entry.interactive_only() || entry.group == services::ProviderGroup::basic) {
        check(!scoped_additional_index(b, pc), "wrong scoped provider group");
    } else {
        auto local = b;
        for (auto suffix : {"#x#y", "#A#B", "#0#z", "#-#+", "#A#?", "#!#A"}) {
            local.symbol = std::string(entry.nid) + suffix;
            local.required.identifier = local.selected->identity.identifier = local.symbol;
            for (auto type : {7, 1, 6, 8}) {
                local.type = type;
                const bool qualified = type != 8 && suffix[1] != '!' && suffix[3] != '?';
                check((scoped_additional_index(local, pc) == index) == qualified,
                      "wrong scoped local index or relocation");
                check(services::progression_index(local, pc).has_value() ==
                      (type == 7 && suffix[1] == 'A' && suffix[3] == 'B'), "changed staged lookup");
            }
        }
    }
    auto wrong = b;
    wrong.target = 0;
    check(!scoped_additional_index(wrong, pc), "missing target");
    wrong = b;
    wrong.selected->source = loader::ProviderSource::guest;
    check(!scoped_additional_index(wrong, pc), "wrong provider source");
    wrong = b;
    wrong.required.abi = 0;
    check(!services::progression_index(wrong, pc) && !scoped_additional_index(wrong, pc), "wrong ABI");
    wrong = b;
    wrong.value = wrong.selected->address = pc + 2;
    check(!services::progression_index(wrong, pc + 2) && !scoped_additional_index(wrong, pc + 2), "wrong slot");
    wrong = b;
    wrong.selected->identity.module = "other.prx";
    check(!services::progression_index(wrong, pc) && !scoped_additional_index(wrong, pc), "wrong provider");
}

// Compare both complete catalogs. Their trampolines differ, but the
// qualified function and the returning / terminal split must agree.
void paired_imports(const loader::LinkOptions& live, const loader::LinkOptions& scoped) {
    using namespace services;
    auto verify = [&](std::string module, std::string_view nid, ProviderGroup group) {
        const auto dep = module + ".prx";
        const auto entry = std::ranges::find_if(progression_imports, [&](const auto& e) {
            return e.module == dep && e.nid == nid;
        });
        check(entry != progression_imports.end() && entry->group == group, "missing interactive operation");
        check_route(entry - progression_imports.begin(), live, scoped);
        for (auto catalog : {&live, &scoped}) {
            for (auto& d : catalog->native_dependencies) {
                if (!std::ranges::count(d.exports, nid, &loader::NativeExport::nid)) continue;
                check(d.dependency == dep && d.module == module && d.library == module &&
                      d.abi == 0x209 && d.module_bits == 0x101 && d.library_bits == 1 &&
                      d.startup == loader::NativeStartup::stateless, "profile qualification mismatch");
            }
        }
        const auto pc = find_offer(scoped, *entry);
        const auto slot = std::ranges::find(scoped_calls, pc, &ScopedCall::pc);
        if (module == "libc") {
            check(slot != scoped_calls.end() && slot->nid == nid && slot->dependency == dep &&
                  slot->terminal == (group == ProviderGroup::terminal), "wrong scoped libc handler");
        } else {
            check(pc >= fallback_base && pc < fallback_end && !(pc & 1), "wrong scoped AGC address");
            const auto& offer = fallback_offers[(pc - fallback_base) / 2];
            check(offer.dependency == dep && offer.library == module && offer.nid == nid, "wrong scoped AGC handler");
        }
    };
    for (auto nid : {"6nths4DHNrs", "AAeX-U5-P3M", "vieBRwlh1Lw"}) verify("libSceAgc", nid, ProviderGroup::reuse);
    for (auto nid : {"6UzEidRZwkg", "+T8Xo6LtFJI", "HF3YllT3mXU"}) verify("libSceAgcDriver", nid, ProviderGroup::submit);
    verify("libc", "L7f7zYwBvZA", ProviderGroup::workers);
    for (auto nid : {"-QgqOT5u2Vk", "W0j6vCxh9Pc"}) verify("libc", nid, ProviderGroup::terminal);
}
}

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "paired") {
        paired_imports(provider_catalog(realtime_providers), provider_catalog(session_providers(nullptr)));
        return 0;
    }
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
