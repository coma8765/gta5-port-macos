#include "runtime/auxiliary_submit.hpp"
#include "runtime/dynamic_import.hpp"
#include "services/direct_memory.hpp"
#include "services/progression.hpp"
#include "services/scoped_equeue.hpp"
#include "services/scoped_map.hpp"

using namespace ps5;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::runtime_error("auxiliary_submit_test_failed at " + std::to_string(line));
}
}

int main() try {
    constexpr uint64_t page = 16384, stack = 0x100000, packet = stack + 32;
    constexpr uint64_t addresses = stack + 64, sizes = stack + 80;
    auto engine = cpu::unicorn();
    auto& memory = engine->memory();
    engine->map(stack, page, 6);
    services::DirectMemory direct;
    direct.allocate(memory, page, page, 12, stack);
    direct.map_named(memory, stack + 8, page, 0x32, 0, 0, page, stack + 16, [&](auto at, auto data) {
        engine->map(at, data.size(), 6);
        engine->protect_data(at, data.size(), 6);
    });
    auto store = [&](uint64_t at, auto value) {
        engine->write(at, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    auto read = [&](uint64_t at) {
        std::array<uint8_t, 8> bytes{};
        engine->read(at, bytes);
        return std::bit_cast<uint64_t>(bytes);
    };
    auto release = [&](uint64_t at, uint32_t value, uint64_t target) {
        store(at, std::array<uint32_t, 8>{0xc0064900, 0x528, 0x42000000, uint32_t(target),
                                          uint32_t(target >> 32), value, 0, 0});
    };
    services::ScopedMap scoped;
    constexpr uint64_t scoped_base = 0x9000000000, slot = stack + 96;
    auto all = [](uint64_t, uint64_t) { return true; };
    for (uint64_t offset : {uint64_t{0}, page}) {
        store(slot, scoped_base + offset);
        check(!scoped.map(*engine, {.rdi=slot, .rsi=page, .rdx=offset ? 2u : 0x32u, .rcx=0x10, .r8=offset},
                          all, all));
    }
    services::Counter clock;
    auto exercise = [&](const auto& mappings, uint64_t base, std::string_view nid) {
        const auto second = base + 64, label = base + 128;
        const bool compute = nid == "gSRnr79F8tQ" || nid == "HF3YllT3mXU";
        const bool multi = nid != "gSRnr79F8tQ" && nid != "AhGvpITrf4M";
        cpu::Registers args{};
        if (compute) {
            args.rdi = 0x58;
            args.rsi = multi ? addresses : packet;
            args.rdx = sizes;
            args.rcx = 2;
        } else {
            args.rdi = multi ? addresses : packet;
            args.rsi = sizes;
            args.rdx = 2;
        }
        services::ScopedEqueue events;
        constexpr uint64_t eq = stack + 128, event = eq + 16, count = event + 32;
        check(!events.dispatch(services::scoped_equeue_nids.front(), memory, {.rdi=eq, .rsi=eq+8}));
        const auto handle = read(eq);
        for (auto id : {0u, 0x20u, 0x58u})
            check(!events.dispatch(services::scoped_agc_add_eq_event_nid, memory, {.rdi=handle, .rsi=id, .rdx=label}));
        uint32_t notifications{};
        uint64_t adjacent = 99;
        auto submit = [&](cpu::Registers r) {
            return runtime::submit_auxiliary(nid, *engine, mappings, clock, r, [&](uint32_t q) {
                check(q == (compute ? r.rdi : 0));
                check(read(label) == (multi ? 2 : 1) && read(label+8) == adjacent);
                events.trigger_graphics(q, 0);
                ++notifications;
            });
        };
        auto drain = [&](uint32_t id) {
            check(events.can_resume(handle) &&
                  events.try_wait(memory, {.rdi=handle, .rsi=event, .rdx=1, .rcx=count}) == 0);
            check(read(event) == id && read(event+16) == id && read(event+24) == label);
            check(!events.can_resume(handle));
        };
        auto reject = [&](cpu::Registers r, std::string_view reason) {
            try { submit(r); }
            catch (const std::runtime_error& e) {
                check(e.what() == reason && !notifications && !events.can_resume(handle));
                check(read(label) == 99 && read(label+8) == 99);
                return;
            }
            check(false);
        };
        store(packet, std::array<uint64_t, 2>{base, 8});
        store(addresses, std::array<uint64_t, 2>{base, second});
        store(sizes, std::array<uint32_t, 2>{8, 8});
        store(label, uint64_t{99});
        store(label+8, uint64_t{99});
        release(base, 1, label);
        release(second, 2, label);
        auto bad = args;
        (compute ? bad.rsi : bad.rdi) = 1;
        reject(bad, multi ? "invalid_submit_array" : "invalid_dcb_descriptor");
        if (compute) {
            bad = args;
            bad.rdi = 0x1f;
            reject(bad, "invalid_acb_queue");
            bad.rdi = 0x59;
            reject(bad, "invalid_acb_queue");
        }
        if (multi) {
            bad = args;
            (compute ? bad.rdx : bad.rsi) = stack + page - 4;
            reject(bad, "invalid_submit_array");
            bad = args;
            (compute ? bad.rcx : bad.rdx) = UINT32_MAX;
            reject(bad, "invalid_submit_count");
            (compute ? bad.rcx : bad.rdx) = 0;
            (compute ? bad.rsi : bad.rdi) = 0;
            check(!submit(bad) && !notifications && !events.can_resume(handle));
            for (auto address : {second+2, base+page-4, base+page, UINT64_MAX-3}) {
                store(addresses+8, address);
                reject(args, "invalid_submit_range");
            }
            store(addresses+8, second);
            store(sizes + 4, 0u);
            reject(args, "invalid_submit_range");
            store(sizes + 4, UINT32_MAX);
            reject(args, "invalid_submit_range");
            store(sizes + 4, 8u);
        }
        const auto last = multi ? second : base;
        // Even an EOP in buffer one must remain invisible if buffer two fails.
        for (auto address : {base, label+4, base+page, UINT64_MAX-7}) {
            release(last, 2, address);
            reject(args, "invalid_submit_target");
        }
        release(last, 2, label);
        store(last+4, 0x529u);
        reject(args, "unsupported_submit_release");
        store(last, 0xc00f4900u);
        reject(args, "truncated_submit_packet");
        store(last, std::array<uint32_t, 5>{0xc0031500, 1, 1, 1, 0x41}); // DISPATCH_DIRECT
        reject(args, "unsupported_submit_packet");
        store(last, std::array<uint32_t, 3>{0xc0012d00, 3, 2}); // DRAW_INDEX_AUTO
        reject(args, "unsupported_submit_packet");
        release(last, multi ? 2 : 1, label);
        const auto plan = runtime::prepare_auxiliary(nid, *engine, mappings, args);
        check(plan.notify && plan.queue == (compute ? 0x58 : 0) && plan.count == (multi ? 2 : 1));
        check(plan.words == 8*plan.count && plan.releases == plan.count && plan.writes.size() == plan.count);
        check(read(label) == 99 && !events.can_resume(handle));
        check(!submit(args) && notifications == 1);
        drain(compute ? 0x58 : 0);
        // WRITE_DATA writes two labels. A later EOP replaces only the first.
        store(base, std::array<uint32_t, 8>{0xc0063700, 0x100200, uint32_t(label), uint32_t(label >> 32),
                                            1, 2, 3, 4});
        adjacent = 0x400000003;
        if (compute) args.rdi = 0x20;
        const auto mixed = runtime::prepare_auxiliary(nid, *engine, mappings, args);
        check(mixed.releases == unsigned(multi) && mixed.writes.size() == 2 + unsigned(multi));
        check(read(label+8) == 99 && !events.can_resume(handle));
        check(!submit(args) && read(label) == (multi ? 2 : 0x200000001) && read(label+8) == adjacent);
        check(notifications == (multi ? 2 : 1));
        if (multi) drain(compute ? 0x20 : 0);
        else check(!events.can_resume(handle));
    };
    for (auto nid : services::auxiliary_submit_nids) {
        const auto index = std::ranges::find(services::progression_imports, nid,
            &services::ProgressionImport::nid) - services::progression_imports.begin();
        loader::Binding b;
        b.symbol = std::string(nid) + "#A#B";
        b.type = 7;
        b.value = services::progression_base + 2 * index;
        b.required = {"libSceAgcDriver.prx", 0x209, "257/1", loader::SymbolKind::function, b.symbol};
        b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, b.value};
        b.decision = loader::BindingDecision::bound;
        const auto cached = runtime::dynamic_import(b, b.value);
        check(cached.matches && cached.service == runtime::Service::progression_fallback);
        const auto& entry = services::progression_imports.at(cached.operation);
        check(entry.group == services::ProviderGroup::submit && entry.nid == nid);
        exercise(direct, services::DirectMemory::base, entry.nid);
        if (nid == services::submit_multi_acbs || nid == services::submit_multi_dcbs ||
            nid == services::submit_agr_multi_dcbs)
            exercise(scoped, scoped_base, nid);
    }
    return 0;
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
