#include "runtime/auxiliary_submit.hpp"
#include "runtime/dynamic_import.hpp"
#include "services/progression.hpp"

using namespace ps5;

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("auxiliary_submit_test_failed");
}
}

int main() try {
    constexpr uint64_t page = 16384, stack = 0x100000, packet = stack + 32;
    constexpr uint64_t base = services::DirectMemory::base, second = base + 64, label = base + 128;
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
    auto release = [&](uint64_t at, uint32_t value, uint32_t target = label) {
        store(at, std::array<uint32_t, 8>{0xc0064900, 0x528, 0x42000000, target, 0, value, 0, 0});
    };
    services::Counter clock;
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
        constexpr uint32_t queue = 0x58;
        const bool compute = nid == "gSRnr79F8tQ" || nid == "HF3YllT3mXU";
        const bool multi = nid != "gSRnr79F8tQ" && nid != "AhGvpITrf4M";
        cpu::Registers args{};
        if (compute) {
            args.rdi = queue;
            args.rsi = multi ? addresses : packet;
            args.rdx = sizes;
            args.rcx = 2;
        } else {
            args.rdi = multi ? addresses : packet;
            args.rsi = sizes;
            args.rdx = 2;
        }
        uint32_t notifications{};
        auto submit = [&](cpu::Registers r) {
            return runtime::submit_auxiliary(entry.nid, *engine, direct, clock, r, [&](uint32_t q) {
                check(q == (compute ? queue : 0));
                check(read(label) == (multi ? 2 : 1));
                ++notifications;
            });
        };
        auto reject = [&](cpu::Registers r, std::string_view reason) {
            try { submit(r); }
            catch (const std::runtime_error& e) {
                check(e.what() == reason && !notifications && read(label) == 99);
                return;
            }
            check(false);
        };
        store(packet, std::array<uint64_t, 2>{base, 8});
        store(addresses, std::array<uint64_t, 2>{base, second});
        store(sizes, std::array<uint32_t, 2>{8, 8});
        store(label, uint64_t{99});
        release(base, 1);
        release(second, 2);
        auto bad = args;
        (compute ? bad.rsi : bad.rdi) = 1;
        reject(bad, multi ? "invalid_submit_array" : "invalid_dcb_descriptor");
        if (compute) {
            bad = args;
            bad.rdi = 0x59;
            reject(bad, "invalid_acb_queue");
        }
        if (multi) {
            bad = args;
            (compute ? bad.rcx : bad.rdx) = UINT32_MAX;
            reject(bad, "invalid_submit_count");
            (compute ? bad.rcx : bad.rdx) = 0;
            (compute ? bad.rsi : bad.rdi) = 0;
            check(!submit(bad));
            store(sizes + 4, UINT32_MAX);
            reject(args, "invalid_submit_range");
            store(sizes + 4, 8u);
        }
        const auto last = multi ? second : base;
        release(last, 2, base);
        reject(args, "invalid_submit_target");
        store(last, 0xc00f4900u);
        reject(args, "truncated_submit_packet");
        store(last, 0xc0061500u);
        reject(args, "unsupported_submit_packet");
        release(last, multi ? 2 : 1);
        check(!submit(args) && notifications == 1);
        if (!multi) {
            store(base, std::array<uint32_t, 8>{0xc0063700, 0x100200, label, 0, 1, 2, 3, 4});
            check(!submit(args) && read(label) == 0x200000001 && read(label + 8) == 0x400000003);
            check(notifications == 1);
        }
    }
    return 0;
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
