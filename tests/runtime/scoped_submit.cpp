#include "scoped_submit.hpp"

using namespace ps5;

namespace {
void check(bool value) {
    if (!value) throw std::runtime_error("scoped_submit_test_failed");
}
}

int main() try {
    constexpr uint64_t page = 0x4000, slot = 0x100000, descriptor = slot + 16;
    constexpr uint64_t base = 0x9000000000, commands = base + page - 8;
    constexpr uint64_t pc = 0x60000000, caller = 0x401000;
    auto engine = cpu::unicorn();
    engine->map(slot, page, 6);
    auto store = [&](uint64_t address, auto value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    services::ScopedMap mappings;
    auto all = [](uint64_t, uint64_t) { return true; };
    cpu::Registers map{.rdi = slot, .rsi = page, .rdx = 0x32, .rcx = 0x10};
    store(slot, base);
    check(!mappings.map(*engine, map, all, all));
    map.r8 = page;
    map.rdx = 2;
    store(slot, base + page);
    check(!mappings.map(*engine, map, all, all));
    check(mappings.owns_virtual(commands, 8) && !mappings.owns_virtual(commands, 12) &&
          !mappings.owns_virtual(base, 0) && !mappings.owns_virtual(UINT64_MAX - 3, 8));

    loader::Binding b{};
    b.target = slot;
    b.symbol = std::string(runtime::submit_dcb_nid) + "#a#+";
    b.required = {"libSceAgcDriver.prx", 0x209, "257/1", loader::SymbolKind::function, b.symbol};
    b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, pc};
    b.decision = loader::BindingDecision::bound;
    b.value = pc;
    store(slot, pc);
    cpu::Registers args{.rdi = descriptor};
    struct Packet { uint64_t address; uint32_t count, flags; };
    static_assert(sizeof(Packet) == 16);
    store(descriptor, Packet{commands, 2, 0});
    store(commands, std::array<uint32_t, 2>{0xc0001200, 9});
    auto submit = [&](const services::ScopedMap& owner, uint64_t continuation = 0x401000) {
        return runtime::live_profile::scoped_submit(*engine, owner, b, pc, continuation, args);
    };
    for (auto type : {1u, 6u, 7u}) {
        b.type = type;
        const auto capture = submit(mappings, caller);
        check(capture.origin == gpu::Origin::live && capture.queue_id == 1 && capture.sequence == 1 &&
              capture.submit_pc == pc && capture.commands.address == commands &&
              capture.commands.words == std::vector<gpu::Word>{0xc0001200, 9} &&
              capture.vertex.words.empty() && capture.fragment.words.empty() && capture.resources.empty());
    }
    const auto snapshot = submit(mappings);
    store(commands + 4, 7u);
    check(snapshot.commands.words.back() == 9 && submit(mappings).commands.words.back() == 7);

    auto reject_site = [&](auto change) {
        const auto original = b;
        auto continuation = caller;
        change(b, continuation);
        try { submit(mappings, continuation); }
        catch (const std::invalid_argument& e) {
            check(std::string_view(e.what()) == "invalid_submit_dcb_site");
            b = original;
            return;
        }
        throw std::runtime_error("accepted invalid submit site");
    };
    reject_site([](auto&, auto& ret) { ret = 0; });
    reject_site([](auto& v, auto&) { v.type = 8; });
    reject_site([](auto& v, auto&) { v.deferred = true; });
    reject_site([](auto& v, auto&) { v.addend = 1; });
    reject_site([](auto& v, auto&) { v.selected.reset(); });
    reject_site([](auto& v, auto&) { v.required.module = "libSceAgc.prx"; });
    reject_site([](auto& v, auto&) { v.required.abi = 0; });
    reject_site([](auto& v, auto&) { v.selected->identity.version = "257/2"; });
    reject_site([](auto& v, auto&) { v.selected->identity.kind = loader::SymbolKind::data; });
    reject_site([](auto& v, auto&) { v.selected->source = loader::ProviderSource::guest; });
    reject_site([](auto& v, auto&) { ++v.selected->address; });
    reject_site([](auto& v, auto&) {
        v.symbol.back() = '?';
        v.required.identifier = v.selected->identity.identifier = v.symbol;
    });

    auto reject = [&](const services::ScopedMap& owner, Packet packet, std::string_view reason) {
        store(descriptor, packet);
        try { submit(owner); }
        catch (const gpu::Error& e) {
            check(reason == e.reason && e.submit_pc == pc && e.queue_id == 1);
            return;
        }
        throw std::runtime_error("accepted invalid submit packet");
    };
    reject({}, {commands, 2, 0}, "unowned_dcb_range");
    reject(mappings, {base + page, 1, 0}, "invalid_dcb_range");
    reject(mappings, {commands, 0, 0}, "invalid_dcb_range");
    reject(mappings, {commands, 2, 1}, "unsupported_dcb_flags");
    reject(mappings, {commands + 1, 1, 0}, "invalid_dcb_range");
    reject(mappings, {UINT64_MAX - 3, 2, 0}, "invalid_dcb_range");
    reject(mappings, {base, gpu::max_submission_words + 1, 0}, "invalid_dcb_range");
    args.rdi++;
    reject(mappings, {commands, 2, 0}, "invalid_dcb_descriptor");
    check(!engine->began_execution());
    return 0;
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
