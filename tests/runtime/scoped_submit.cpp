#include "scoped_submit.hpp"
#include "scoped_release.hpp"
#include "scoped_packets.hpp"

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
    {
        constexpr auto dcb = slot + 128, cursor = slot + 256;
        engine->protect_data(slot, page, 6);
        store(dcb, std::array<uint64_t, 7>{cursor, slot + page, cursor, slot + page});
        auto event = [&](uint64_t kind, uint64_t address) {
            return runtime::live_profile::scoped_event_write(*engine, {.rdi=dcb, .rsi=kind, .rdx=address});
        };
        for (auto [kind, address] : {std::pair{0x40, 0}, {0x38, 0}, {0x39, 4}}) {
            bool rejected = false;
            try { event(kind, address); }
            catch (const std::runtime_error&) { rejected = true; }
            check(rejected);
        }
        check(event(0x107, 3) == cursor && event(15, 0) == cursor + 8 &&
              event(16, 0) == cursor + 16 && event(46, 0) == cursor + 24 &&
              event(0x38, base) == cursor + 32 && event(0x39, base + 8) == cursor + 48);
        std::array<uint8_t, 64> bytes{};
        engine->read(cursor, bytes);
        check(std::bit_cast<std::array<uint32_t, 16>>(bytes) == std::array<uint32_t, 16>{
            0xc0004600, 0x407, 0xc0004600, 0x40f, 0xc0004600, 0x410, 0xc0004600, 46,
            0xc0024600, 0x138, 0, 0x90, 0xc0024600, 0x139, 8, 0x90});

        auto nop = [&](uint64_t count) {
            return runtime::live_profile::scoped_nop(*engine, {.rdi = dcb, .rsi = count});
        };
        store(cursor + 64, std::array<uint64_t, 3>{UINT64_MAX, UINT64_MAX, UINT64_MAX});
        for (auto count : {0u, 0x4002u}) {
            bool rejected = false;
            try { nop(count); }
            catch (const std::runtime_error& err) {
                rejected = std::string_view(err.what()) == "invalid_agc_nop_count";
            }
            check(rejected);
        }
        check(nop(0x100000001ull) == cursor + 64 && nop(4) == cursor + 68);
        std::array<uint8_t, 24> padding{};
        engine->read(cursor + 64, padding);
        check(std::bit_cast<std::array<uint32_t, 6>>(padding) ==
              std::array<uint32_t, 6>{0xffff1000, 0xc0021000, 0, 0, 0, UINT32_MAX});
    }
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
        auto agr = b;
        agr.symbol = std::string(runtime::live_profile::submit_agr_nid) + "#a#+";
        agr.required.identifier = agr.selected->identity.identifier = agr.symbol;
        const auto alias = runtime::live_profile::scoped_submit_packet<false, true>(
            *engine, mappings, agr, pc, caller, args);
        const auto capture = submit(mappings, caller);
        check(alias.queue_id == 1 && alias.commands.words == capture.commands.words);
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

    // Keep both the descriptor and DCB in writable GPU memory so overlap
    // failures cannot be explained by a missing mapping or access right.
    constexpr uint64_t dcb = base + 0x100, desc = base + 0x400, labels = base + 0x800;
    constexpr uint64_t cpu_only = base + page, foreign = base + 2 * page;
    args.rdi = desc;
    engine->map(foreign, page, 6);
    engine->protect_data(foreign, page, 6);
    check(mappings.owns_virtual(cpu_only, 8) && !engine->gpu_writable(cpu_only, 8) &&
          !mappings.owns_virtual(foreign, 8) && engine->gpu_writable(foreign, 8));
    using Release = std::array<uint32_t, 8>;
    auto release = [](uint32_t select, uint64_t address, uint64_t value) -> Release {
        return {0xc0064900, 0x06000528, select, uint32_t(address), uint32_t(address >> 32),
                uint32_t(value), uint32_t(value >> 32), 0};
    };
    constexpr uint32_t timestamp = 0x60000000, immediate = 0x40000000;
    constexpr uint64_t payload = 0xfedcba9876543210, sentinel = 0xaaaaaaaaaaaaaaaa;
    const std::array packets{
        release(timestamp, labels, payload),
        release(immediate, labels + 8, payload),
        release(immediate, labels + 16, 1),
        release(timestamp, labels + 16, 0),
    };
    auto capture_releases = [&](const auto& stream, uint32_t count = 32) {
        store(dcb, stream);
        store(desc, Packet{dcb, count, 0});
        return submit(mappings);
    };
    using Labels = std::array<uint64_t, 5>;
    constexpr Labels initial{sentinel, sentinel, sentinel, sentinel, sentinel};
    store(labels - 8, initial);
    constexpr uint64_t tick = 0xabcdef12ffffffff;
    unsigned samples = 0;
    auto execute = [&](const gpu::SubmissionCapture& capture) {
        return runtime::live_profile::execute_scoped_releases(
            *engine, mappings, capture, [&] { return tick + samples++; }, desc);
    };
    check(execute(capture_releases(packets)) == packets.size() && samples == 2);
    std::array<uint8_t, sizeof(Labels)> result{};
    engine->read(labels - 8, result);
    check(std::bit_cast<Labels>(result) == Labels{sentinel, tick, payload, tick + 1, sentinel});

    // A bad final packet must reject the entire stream before even sampling
    // a clock. Compare all mapped bytes, including both protected inputs.
    auto rejected_release = [&](Release last, uint32_t count = 32, bool stale = false) {
        auto stream = packets;
        stream.back() = last;
        store(labels - 8, initial);
        const auto capture = capture_releases(stream, count);
        if (stale) store(dcb + 13 * 4, 0x89abcdefu); // still a valid immediate
        auto snapshot_pages = [&] {
            std::array<std::array<uint8_t, page>, 3> bytes{};
            for (size_t i = 0; i < bytes.size(); ++i) engine->read(base + i * page, bytes[i]);
            return bytes;
        };
        const auto before = snapshot_pages();
        samples = 0;
        try { execute(capture); }
        catch (const std::runtime_error&) {
            check(!samples && before == snapshot_pages());
            return;
        }
        throw std::runtime_error("accepted invalid scoped release");
    };
    for (auto address : {dcb + 8, desc + 8, labels + 4, cpu_only, foreign})
        rejected_release(release(immediate, address, payload));
    for (size_t field : {0, 1, 2, 7}) {
        auto altered = packets.back();
        altered[field] ^= 1;
        rejected_release(altered);
    }
    rejected_release(release(0x20000000, labels, payload));
    rejected_release({0xc0001200, 0}, 26);
    rejected_release(packets.back(), 31);
    rejected_release(packets.back(), 32, true);
    // Exercise the same commit loop against live memory with a failure
    // injected after the second label has already changed.
    namespace detail = runtime::live_profile::scoped_detail;
    const auto old = std::bit_cast<detail::ReleaseBytes>(sentinel);
    const std::array staged{detail::ReleaseWrite{labels, 1, old, false},
                            detail::ReleaseWrite{labels + 8, 2, old, false}};
    for (bool throws : {false, true}) {
        unsigned calls = 0;
        bool rejected = false;
        try {
            detail::publish_releases(staged, [&](uint64_t address, const auto& bytes) {
                const auto status = engine->memory().write(address, bytes);
                if (++calls == 2) {
                    if (throws) throw std::runtime_error("injected_write_error");
                    return cpu::CopyResult::protected_access;
                }
                return status;
            });
        } catch (const std::runtime_error& error) {
            rejected = std::string_view(error.what()) ==
                       (throws ? "injected_write_error" : "scoped_release_write_failed");
        }
        std::array<uint8_t, sizeof(initial)> restored{};
        engine->read(labels - 8, restored);
        check(rejected && calls == 4 && std::bit_cast<Labels>(restored) == initial);
    }
    auto acb = b;
    acb.symbol = "gSRnr79F8tQ#a#+";
    acb.required.identifier = acb.selected->identity.identifier = acb.symbol;
    auto submit_acb = [&](const loader::Binding& site, uint64_t queue, uint64_t packet) {
        return runtime::live_profile::scoped_submit_acb(
            *engine, mappings, site, pc, caller, {.rdi = queue, .rsi = packet});
    };
    store(dcb, packets);
    store(desc, Packet{dcb, 32, 0});
    for (uint64_t queue : {0x20ull, 0x58ull, 0xdeadbeef00000020ull}) {
        const auto capture = submit_acb(acb, queue, desc);
        check(capture.origin == gpu::Origin::live && capture.submit_pc == pc &&
              capture.queue_id == uint32_t(queue) + 1 && capture.sequence == 1 &&
              capture.commands.address == dcb && capture.commands.words == submit(mappings).commands.words);
        store(labels - 8, initial);
        samples = 0;
        check(execute(capture) == packets.size() && samples == 2);
        engine->read(labels - 8, result);
        check(std::bit_cast<Labels>(result) == Labels{sentinel, tick, payload, tick + 1, sentinel});
    }
    bool wrong_nid = false;
    try { submit_acb(b, 0x20, desc); }
    catch (const std::invalid_argument& e) {
        wrong_nid = std::string_view(e.what()) == "invalid_submit_acb_site";
    }
    check(wrong_nid);
    for (uint64_t queue : {0ull, 0x1full, 0x59ull, 0x100000059ull, 0xffffffffull}) {
        bool invalid = false;
        try { submit_acb(acb, queue, desc); }
        catch (const std::runtime_error& e) {
            invalid = std::string_view(e.what()) == "invalid_acb_queue";
        }
        check(invalid);
    }
    auto reject_acb = [&](uint64_t packet, std::string_view reason) {
        try { submit_acb(acb, 0x58, packet); }
        catch (const gpu::Error& e) {
            check(e.reason == reason && e.queue_id == 0x59 && e.submit_pc == pc);
            return;
        }
        throw std::runtime_error("accepted invalid ACB packet");
    };
    reject_acb(0, "invalid_dcb_descriptor");
    reject_acb(desc + 1, "invalid_dcb_descriptor");
    store(desc, Packet{cpu_only, 8, 0});
    reject_acb(desc, "invalid_dcb_range");
    store(desc, Packet{foreign, 8, 0});
    reject_acb(desc, "unowned_dcb_range");
    check(!engine->began_execution());
    return 0;
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
