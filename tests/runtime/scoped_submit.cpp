#include "scoped_submit.hpp"
#include "scoped_release.hpp"
#include "scoped_packets.hpp"
#include "scoped_capture.hpp"
#include "scoped_write_set.hpp"
#include "scoped_graphics.hpp"
#include "scoped_chain_sync.hpp"
#include "scoped_chain_draw.hpp"
#include "scoped_copy_plan.hpp"
#include <string_view>

using namespace ps5;

namespace {
void check(bool value) {
    if (!value) throw std::runtime_error("scoped_submit_test_failed");
}

void test_suspend_point(cpu::GuestMemory& memory) {
    using namespace runtime::live_profile;
    struct Capture {
        std::vector<uint32_t> observed;
        void suspend(uint32_t serial) { observed.push_back(serial); }
    };
    services::ScopedAgc agc;
    std::array<uint32_t, compute_end> serials{};
    serials[0] = 7;
    serials[compute_begin] = 42;
    auto expected = serials;
    uint64_t points = 3;
    std::optional<Capture> capture{std::in_place};
    auto suspend = [&] { return scoped_suspend_point(agc, serials, points, capture); };
    try {
        suspend();
        check(false);
    } catch (const std::runtime_error& error) {
        check(std::string_view(error.what()) == "invalid_agc_setup");
    }
    check(serials == expected && points == 3 && capture->observed.empty());
    check(!agc.initialize(memory, 0, 7));
    check(!suspend() && !suspend());
    expected[0] = 9;
    check(serials == expected && points == 5 && capture->observed == std::vector<uint32_t>{8, 9});
    capture.reset();
    check(!suspend());
    expected[0] = 10;
    check(serials == expected && points == 6);
}
}

#include "scoped_rewind_limits_test.hpp"
#include "scoped_wave_image_test.hpp"
#include "scoped_wave_dcc_test.hpp"

int main() try {
    test_scoped_rewind_limits();
    test_wave_image();
    scoped_wave_dcc_test();
    runtime::live_profile::test_scoped_copy_plan();
    constexpr uint64_t page = 0x4000, slot = 0x100000, descriptor = slot + 16;
    constexpr uint64_t base = 0x9000000000, commands = base + page - 8;
    constexpr uint64_t pc = 0x60000000, caller = 0x401000;
    auto engine = cpu::unicorn();
    test_suspend_point(engine->memory());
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
    services::ScopedAgc agc;
    auto submit = [&](const services::ScopedMap& owner, uint64_t continuation = 0x401000) {
        return runtime::live_profile::scoped_submit_packet(*engine, owner, agc, runtime::submit_dcb_nid,
                                                           b, pc, continuation, args, 1);
    };
    b.type = 7;
    try {
        submit(mappings);
        check(false);
    } catch (const gpu::Error& error) {
        check(std::string_view(error.reason) == "invalid_agc_setup");
    }
    check(!agc.initialize(engine->memory(), 0, 7));
    services::ScopedAgc legacy;
    check(!legacy.initialize(engine->memory(), 0, 13));
    const auto v13 = runtime::live_profile::scoped_submit_packet(
        *engine, mappings, legacy, runtime::submit_dcb_nid, b, pc, caller, args, 1);
    check(v13 == submit(mappings));
    for (auto type : {1u, 6u, 7u}) {
        b.type = type;
        auto agr = b;
        agr.symbol = std::string(runtime::live_profile::submit_agr_nid) + "#a#+";
        agr.required.identifier = agr.selected->identity.identifier = agr.symbol;
        const auto alias = runtime::live_profile::scoped_submit_packet(
            *engine, mappings, agc, runtime::live_profile::submit_agr_nid, agr, pc, caller, args, 1);
        const auto capture = submit(mappings, caller);
        check(alias.queue_id == 1 && alias.commands.words == capture.commands.words);
        check(capture.origin == gpu::Origin::live && capture.queue_id == 1 && capture.sequence == 1 &&
              capture.submit_pc == pc && capture.commands.address == commands &&
              capture.commands.words == std::vector<gpu::Word>{0xc0001200, 9} &&
              capture.vertex.words.empty() && capture.fragment.words.empty() && capture.resources.empty());
    }
    const auto later = runtime::live_profile::scoped_submit_packet(
        *engine, mappings, agc, runtime::submit_dcb_nid, b, pc, caller, args, 17);
    check(later.queue_id == 1 && later.sequence == 17);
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

    // Queue 1 publishes compute user registers and labels as a single submission.
    {
        runtime::live_profile::ScopedQueueRegisters registers{};
        std::array<uint32_t, 42> stream{0xc0107600, 0x240};
        std::array<uint32_t, 16> expected{};
        for (unsigned i = 0; i < expected.size(); ++i)
            stream[i + 2] = expected[i] = 0x12340000u + i;
        std::ranges::copy(release(timestamp, labels, 0), stream.begin() + 18);
        std::ranges::copy(release(timestamp, labels + 8, 0), stream.begin() + 26);
        std::ranges::copy(release(immediate, labels + 16, payload), stream.begin() + 34);
        auto run = [&](const gpu::SubmissionCapture& capture) {
            return registers.execute(*engine, mappings, capture, [&] { return tick + samples++; }, desc);
        };
        store(labels - 8, initial);
        samples = 0;
        auto candidate = capture_releases(stream, stream.size());
        check(registers.matches(candidate));
        check(run(candidate) == 3 && samples == 2);
        engine->read(labels - 8, result);
        check(std::bit_cast<Labels>(result) == Labels{sentinel, tick, tick + 1, payload, sentinel});
        check(registers.words == expected && std::ranges::all_of(registers.present, [](bool b) { return b; }));

        // A prefix alone cannot distinguish a label update from a mixed stream.
        // Keep a later release intact and replace only the middle eight words.
        auto& mixed = candidate.commands.words;
        mixed[36] = 0x42000000; // terminal interrupt belongs to graphics
        check(!registers.matches(candidate));
        mixed[36] = immediate;
        std::ranges::copy(std::array<uint32_t, 8>{0xc0031500, 1, 1, 1, 0x41, 0xc0017600, 0x240, 7},
                          mixed.begin() + 26);
        check(!registers.matches(candidate));
        mixed = {0xc0017600, 0x240, 0xc0031500, 0xc0017600, 0x24f, 0xc0064900};
        check(!registers.matches(candidate));
        mixed.insert(mixed.end(), stream.begin() + 18, stream.end());
        check(registers.matches(candidate)); // opcode-like register values are data
        candidate.queue_id = 2;
        check(!registers.matches(candidate));

        // A late label failure must not publish a replacement register set.
        stream[2] ^= 1;
        auto page_bytes = [&] {
            std::array<uint8_t, page> bytes{};
            engine->read(base, bytes);
            return bytes;
        };
        auto reject_stream = [&](const auto& words, uint32_t count,
                                 std::string_view reason = "unsupported_scoped_submission") {
            store(labels - 8, initial);
            const auto capture = capture_releases(words, count);
            check(registers.matches(capture) == (reason != "unsupported_scoped_submission"));
            if (reason == "stale_scoped_commands") store(dcb + 8, expected[0]);
            const auto before = page_bytes();
            const auto saved = registers;
            samples = 0;
            bool failed = false;
            try { (void)run(capture); }
            catch (const std::runtime_error& e) { failed = e.what() == reason; }
            check(failed && !samples && page_bytes() == before &&
                  registers.words == saved.words && registers.present == saved.present &&
                  registers.pixel == saved.pixel && registers.pixel_present == saved.pixel_present &&
                  registers.vertex == saved.vertex && registers.vertex_present == saved.vertex_present);
        };
        reject_stream(stream, 17); // missing final SET_SH_REG value
        reject_stream(stream, 18); // no label release
        reject_stream(stream, stream.size() - 1); // truncated final release
        reject_stream(stream, stream.size(), "stale_scoped_commands");
        auto crossing = stream;
        crossing[1] = 0x241;
        reject_stream(crossing, crossing.size());
        std::ranges::copy(release(immediate, dcb + 8, payload), stream.begin() + 34);
        reject_stream(stream, stream.size(), "invalid_scoped_release_target");

        // Interleave both graphics banks, touching each end and leaving holes.
        // A written zero must remain distinguishable from an untouched slot.
        std::array<uint32_t, 32> graphics{
            0xc0027600, 0x0c, 0, 11,
            0xc0027600, 0x8c, 20, 21,
            0xc0027600, 0x2a, 18, 19,
            0xc0027600, 0xaa, 26, 27};
        std::ranges::copy(release(timestamp, labels, 0), graphics.begin() + 16);
        std::ranges::copy(release(immediate, labels + 8, payload), graphics.begin() + 24);
        store(labels - 8, initial);
        samples = 0;
        const auto update = capture_releases(graphics, graphics.size());
        check(registers.matches(update) && run(update) == 2 && samples == 1);
        engine->read(labels - 8, result);
        check(std::bit_cast<Labels>(result) == Labels{sentinel, tick, payload, sentinel, sentinel});
        check(registers.words == expected && std::ranges::all_of(registers.present, [](bool b) { return b; }));
        std::array<uint32_t, 32> pixel{0, 11}, vertex{20, 21};
        pixel[30] = 18;
        pixel[31] = 19;
        vertex[30] = 26;
        vertex[31] = 27;
        check(registers.pixel == pixel && registers.vertex == vertex);
        for (size_t i = 0; i < pixel.size(); ++i) {
            const bool written = i < 2 || i >= 30;
            check(registers.pixel_present[i] == written && registers.vertex_present[i] == written);
        }

        // Pending updates would change both values and presence masks.
        ++graphics[1];
        ++graphics[5];
        for (auto index : {9u, 13u}) {
            auto overrun = graphics;
            ++overrun[index]; // two values starting at the final slot
            reject_stream(overrun, overrun.size());
        }
        std::ranges::copy(release(immediate, desc, payload), graphics.begin() + 24);
        reject_stream(graphics, graphics.size(), "invalid_scoped_release_target");
    }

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
        return runtime::live_profile::scoped_submit_packet(
            *engine, mappings, agc, runtime::live_profile::submit_acb_nid, site, pc, caller,
            {.rdi = queue, .rsi = packet}, 1);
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
    const auto queued = runtime::live_profile::scoped_submit_packet(
        *engine, mappings, agc, runtime::live_profile::submit_acb_nid, acb, pc, caller,
        {.rdi = 0x58, .rsi = desc}, 23);
    check(queued.queue_id == 0x59 && queued.sequence == 23);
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
    store(desc, Packet{desc - 4, 2, 0});
    reject_acb(desc, "agc_descriptor_alias");
    reject_acb(0, "invalid_dcb_descriptor");
    reject_acb(desc + 1, "invalid_dcb_descriptor");
    store(desc, Packet{cpu_only, 8, 0});
    reject_acb(desc, "invalid_dcb_range");
    store(desc, Packet{foreign, 8, 0});
    reject_acb(desc, "unowned_dcb_range");
    {
        using runtime::live_profile::ScopedWriteSet;
        // Word 1 looks like a scratch NOP but is inside the first packet.
        constexpr std::array<uint32_t, 12> stream{0xc0001000, 0xc0081000, 0xc0081000};
        constexpr uint64_t scratch = dcb + 4 * 4, input = base + 0xa00;
        store(labels - 8, initial);
        store(input, sentinel);
        store(input + 16, sentinel);
        store(input + 32, sentinel);
        auto capture = capture_releases(stream, stream.size());
        capture.vertex = {input, {0xaaaaaaaa, 0xaaaaaaaa}};
        capture.fragment = {input + 16, {0xaaaaaaaa, 0xaaaaaaaa}};
        capture.resources.push_back({input + 32, {old.begin(), old.end()}});
        const auto pristine = capture;
        const auto first = std::bit_cast<detail::ReleaseBytes>(payload);
        const auto second = std::bit_cast<detail::ReleaseBytes>(tick);
        auto pages = [&] {
            std::array<std::array<uint8_t, page>, 3> bytes{};
            for (size_t i = 0; i < bytes.size(); ++i) engine->read(base + i * page, bytes[i]);
            return bytes;
        };
        const auto before = pages();
        auto fails = [](std::string_view reason, auto operation) {
            try { operation(); }
            catch (const std::runtime_error& e) {
                check(reason == e.what());
                return;
            }
            throw std::runtime_error("expected write journal rejection");
        };
        auto reject_last = [&](std::string_view reason, auto last) {
            ScopedWriteSet journal(*engine, mappings, capture, desc);
            journal.stage(labels, first);
            journal.stage_scratch(2, scratch, 1);
            fails(reason, [&] { last(journal); });
            fails("closed_scoped_write_set", [&] { journal.commit(); });
            check(capture == pristine && pages() == before);
        };
        for (auto at : {cpu_only, foreign, base + page - 4})
            reject_last("invalid_scoped_write_target", [&](auto& j) { j.stage(at, first); });
        for (auto at : {desc + 12, input, input + 16, input + 32})
            reject_last("scoped_write_input_alias", [&](auto& j) { j.stage(at, first); });
        reject_last("scoped_write_command_alias", [&](auto& j) { j.stage(scratch, first); });
        for (auto at : {labels - 4, labels + 4})
            reject_last("partial_scoped_write_overlap", [&](auto& j) { j.stage(at, second); });
        reject_last("partial_scoped_write_overlap", [&](auto& j) {
            j.stage(labels, std::span(second).first(4));
        });
        for (auto at : {dcb + 8, scratch + 1, dcb + sizeof(stream)})
            reject_last("invalid_scoped_scratch_target", [&](auto& j) { j.stage_scratch(2, at, 1); });
        reject_last("invalid_scoped_scratch_target", [&](auto& j) { j.stage_scratch(1, scratch, 1); });
        // Charge duplicates against the total even though the final range
        // is one small area of writable storage.
        reject_last("scoped_write_budget", [&](auto& j) {
            const std::array<uint8_t, 4096> block{};
            for (size_t i = 0; i < gpu::max_submission_bytes / block.size(); ++i)
                j.stage(base + 0x2000, block);
        });
        ScopedWriteSet stale(*engine, mappings, capture, desc);
        stale.stage(labels, first);
        stale.stage(labels + 8, second);
        store(labels + 8, tick);
        const auto changed = pages();
        fails("stale_scoped_write_target", [&] { stale.commit(); });
        check(pages() == changed && capture == pristine);
        store(labels + 8, sentinel);

        ScopedWriteSet journal(*engine, mappings, capture, desc);
        journal.stage(labels, first);
        journal.stage_scratch(2, scratch, 0);
        journal.stage(labels, second);
        journal.stage_scratch(2, scratch, 1);
        check(journal.size() == 4 && journal.bytes() == 24 && pages() == before);
        journal.commit();
        auto expected = before;
        std::copy(second.begin(), second.end(), expected[0].begin() + (labels - base));
        expected[0][scratch - base] = 1;
        check(pages() == expected && capture == pristine);
        fails("closed_scoped_write_set", [&] { journal.commit(); });
    }
    {
        constexpr uint64_t cx = base + 0x1000, uc = base + 0x1100, sh = base + 0x1200;
        constexpr uint64_t code = base + 0x2000;
        constexpr std::array<uint32_t, 4> context{0x1b6, 0x8000, 0x203, 0x01234567};
        constexpr std::array<uint32_t, 2> config{0x24a, 0x1234};
        constexpr std::array<uint32_t, 4> program{8, uint32_t(code >> 8), 9, 0xcafe0000};
        store(cx, context);
        store(uc, config);
        store(sh, program);
        services::ScopedShader shaders;
        auto owned = [&](uint64_t at, size_t bytes, bool) {
            return mappings.owns_virtual(at, bytes) && engine->gpu_readable(at, bytes);
        };
        auto indirect = [](uint32_t header, uint64_t table, uint32_t count) {
            return std::array<uint32_t, 5>{
                header, uint32_t(table), uint32_t(table >> 32), 0x80000000, count};
        };
        const auto cx_packet = indirect(0xc0039f00, cx, 2);
        const auto uc_packet = indirect(0xc0036400, uc, 1);
        const auto sh_packet = indirect(0xc0036300, sh, 2);
        auto root = [&](auto last) {
            const std::array stream{cx_packet, uc_packet, cx_packet, uc_packet, last};
            store(dcb, stream);
            store(desc, Packet{dcb, sizeof(stream) / sizeof(uint32_t), 0});
            return submit(mappings);
        };
        auto capture_state = [&](gpu::SubmissionCapture& capture) {
            runtime::live_profile::capture_scoped_state(*engine, mappings, shaders, desc, capture, owned);
        };
        auto packed_state = [&](gpu::SubmissionCapture& capture) {
            runtime::live_profile::capture_scoped_state(*engine, mappings, shaders, desc, capture, owned,
                nullptr, nullptr, runtime::live_profile::ScopedTableLayout::packed);
        };
        {
            // More packet intervals than PS5S slots, submitted in reverse address order.
            constexpr uint32_t count = gpu::max_submission_resources + 1;
            constexpr uint64_t stream = base + 0x2800, first = base + 0x1300;
            auto many = [&](uint32_t stride) {
                for (uint32_t i = 0; i < count; ++i) {
                    const auto at = first + i * stride;
                    store(at, std::array<uint32_t, 2>{0x24a, i});
                    store(stream + (count-1-i)*20, indirect(0xc0036400, at, 1));
                }
                store(desc, Packet{stream, count*5, 0});
                return submit(mappings);
            };
            auto dense = many(8);
            auto original = dense;
            auto reject = [&](auto& candidate, auto& stage, std::string_view reason) {
                const auto before = candidate;
                try { stage(candidate); check(false); }
                catch (const gpu::Error& error) { check(reason == error.reason); }
                check(candidate == before);
            };
            reject(original, capture_state, "invalid_submission_resource_count");
            packed_state(dense);
            check(dense.resources.size() == 1 && dense.resources.front().bytes.size() == count * 8);
            check(gpu::decode_submission(gpu::encode_submission(dense)) == dense);
            const std::array snapshots{gpu::Snapshot{first, dense.resources.front().bytes}};
            const auto packets = gpu::inspect({dense.commands.words, snapshots});
            check(packets.size() == count);
            for (size_t i = 0; i < count; ++i)
                check(packets[i].pairs == std::vector<uint32_t>{0x24a, uint32_t(count-1-i)});
            // A partial alias late in the stream must not be hidden by packing.
            store(stream + (count-1)*20, indirect(0xc0036400, first+4, 1));
            auto overlapping = submit(mappings);
            reject(overlapping, packed_state, "overlapping_submission_buffers");
            auto sparse = many(16);
            reject(sparse, packed_state, "invalid_submission_resource_count");
        }
        auto exact = [](const auto& capture, uint64_t at, const auto& value) {
            const auto bytes = std::bit_cast<std::array<uint8_t, sizeof(value)>>(value);
            return std::ranges::count(capture.resources, gpu::Resource{at, {bytes.begin(), bytes.end()}}) == 1;
        };
        auto tables = root(uc_packet);
        const auto original = tables.commands;
        capture_state(tables);
        check(tables.commands == original && tables.resources.size() == 2 &&
              exact(tables, cx, context) && exact(tables, uc, config));
        // Fail only after two valid tables have been visited. Neither may
        // leak into the caller's capture if the final packet is invalid.
        auto reject_table = [&](auto last, std::string_view reason) {
            auto candidate = root(last);
            const auto before = candidate;
            bool failed = false;
            try { capture_state(candidate); }
            catch (const gpu::Error& e) { failed = reason == e.reason; }
            catch (const std::runtime_error& e) { failed = reason == e.what(); }
            check(failed && candidate == before);
        };
        for (uint64_t address : {cpu_only, foreign, base + 3 * page})
            reject_table(indirect(0xc0039f00, address, 2), "unowned_scoped_resource");
        reject_table(indirect(0xc0039f00, desc, 2), "invalid_scoped_resource");
        reject_table(indirect(0xc0039f00, dcb + 8, 2), "overlapping_submission_buffers");
        reject_table(sh_packet, "unverified_scoped_shader");
        reject_table(std::array<uint32_t, 5>{0xc0031500, 1, 1, 1, 0x41}, "unverified_scoped_dispatch");

        reject_table(std::array<uint32_t, 5>{0xc0012d00, 3, 2, 0x80000000, 0x80000000},
                     "unverified_scoped_draw");

        // The original packets are valid and their tables remain owned. A
        // changed command must discard all staged resources and dispatches.
        auto stale = root(uc_packet);
        const auto before = stale;
        store(dcb + 4, uint32_t(uc));
        std::vector<runtime::live_profile::ScopedDispatchState> states(1);
        bool rejected = false;
        try {
            runtime::live_profile::capture_scoped_state(*engine, mappings, shaders, desc, stale, owned, &states);
        } catch (const gpu::Error& error) {
            rejected = std::string_view(error.reason) == "stale_agc_commands" &&
                       error.queue_id == stale.queue_id && error.submit_pc == pc && error.draw_index == 0;
        }
        check(rejected && stale == before && states.size() == 1);

        // A minimal pixel header with its only relative SH pair at byte 96.
        // Register it through the service and compare the relocated image.
        constexpr uint64_t header = base + 0x1800;
        constexpr std::array<uint32_t, 2> image{0xbf800000, 0xbf810000};
        std::array<uint32_t, 28> metadata{};
        metadata[0] = 0x34333231;
        metadata[1] = 0x18;
        metadata[8] = 96 - 32;
        metadata[16] = sizeof(metadata);
        metadata[17] = sizeof(image);
        metadata[22] = 1u << 16; // type at byte 90
        metadata[23] = 2;        // SH pair count at byte 92
        metadata[24] = 8;
        metadata[26] = 9;
        metadata[27] = program[3];
        store(header, metadata);
        store(code, image);
        check(!shaders.create(engine->memory(), slot + 64, header, code, owned));
        std::array<uint8_t, sizeof(metadata)> relocated{};
        engine->read(header, relocated);
        auto registered = root(sh_packet);
        capture_state(registered);
        check(registered.resources.size() == 5 && exact(registered, cx, context) &&
              exact(registered, uc, config) && exact(registered, sh, program) &&
              exact(registered, header, relocated) && exact(registered, code, image));
        auto embedded = root(indirect(0xc0036300, header + 96, 2));
        packed_state(embedded);
        check(embedded.resources.size() == 4 && exact(embedded, header, relocated) && exact(embedded, code, image));
        auto direct = root(std::array<uint32_t, 5>{0xc0037600, 8, program[1], program[3], 0});
        capture_state(direct);
        check(direct.resources.size() == 4 && exact(direct, header, relocated) && exact(direct, code, image));
        for (auto first : {6u, 9u})
            reject_table(std::array<uint32_t, 5>{0xc0037600, first, 0, 0, 0}, "invalid_scoped_shader_pair");
        reject_table(indirect(0xc0036300, sh + 8, 1), "invalid_scoped_shader_pair");
        store(header, 0u);
        reject_table(sh_packet, "unverified_scoped_shader");

        // Retain the child and its table even with a zero predicate. Capture
        // records the dependencies without deciding whether the child runs.
        constexpr uint64_t pred = base + 0x2400, child = base + 0x2500;
        constexpr std::array<uint32_t, 12> jump{
            0xc0022000, 0x31100, uint32_t(pred), uint32_t(pred >> 32),
            0xc0023f01, uint32_t(child), uint32_t(child >> 32), 0x0f200005,
            0xc0022000, 0x1100, 0, 0};
        store(pred, uint64_t{0});
        store(child, uc_packet);
        store(dcb, jump);
        store(desc, Packet{dcb, 12, 0});
        auto nested = submit(mappings);
        capture_state(nested);
        check(nested.resources.size() == 3 && exact(nested, pred, uint64_t{0}) &&
              exact(nested, child, uc_packet) && exact(nested, uc, config));

        // No compute state is required to present or signal a release.
        using namespace runtime::live_profile;
        constexpr std::array<uint32_t, 10> display{
            0xc0021018, 7, 2, 0, 0xc004105c, 7, 2, 1, 13, 1};
        for (auto select : {0u, immediate, 0x42000000u}) {
            std::array<uint32_t, 18> stream{};
            std::ranges::copy(display, stream.begin());
            std::ranges::copy(release(select, labels, payload), stream.begin() + display.size());
            store(labels, sentinel);
            auto capture = capture_releases(stream, select ? stream.size() : display.size());
            check(scoped_queue_work(capture, true) == ScopedQueueWork::initial);
            std::vector<ScopedDispatchState> states;
            capture_scoped_state(*engine, mappings, shaders, desc, capture, owned, &states);
            check(states.empty());
            const auto units = plan_scoped_graphics(capture.commands.words, dcb);
            ScopedWriteSet journal(*engine, mappings, capture, desc);
            const auto frame = stage_scoped_graphics(capture, units, states, journal, [] { return tick; });
            check(frame.handle == 7 && frame.index == 2 && frame.argument == (1ull << 32) + 13 &&
                  frame.sync.interrupt == (select == 0x42000000u) && frame.sync.releases == !!select);
            auto read_label = [&] {
                std::array<uint8_t, 8> bytes{};
                engine->read(labels, bytes);
                return std::bit_cast<uint64_t>(bytes);
            };
            check(read_label() == sentinel);
            journal.commit();
            check(read_label() == (select ? payload : sentinel));
        }
        // A zero predicate skips a potential write. A nonzero high word
        // must reach the unsupported release and prevent publication.
        for (uint64_t predicate : {0ull, 1ull << 32}) {
            std::array<uint32_t, 22> stream{};
            std::ranges::copy(jump, stream.begin());
            stream[7] = 0x0f200008;
            std::ranges::copy(display, stream.begin() + jump.size());
            store(pred, predicate);
            store(child, release(immediate, labels, payload));
            store(labels, sentinel);
            auto capture = capture_releases(stream, stream.size());
            capture_state(capture);
            const auto units = plan_scoped_graphics(capture.commands.words, dcb);
            ScopedWriteSet journal(*engine, mappings, capture, desc);
            bool rejected = false;
            try {
                const auto frame = stage_scoped_graphics(capture, units, {}, journal, [] { return tick; });
                check(frame.handle == 7 && !frame.sync.releases && !frame.sync.interrupt);
            } catch (const std::runtime_error& error) {
                if (std::string_view(error.what()) != "unsupported_scoped_child_draw") throw;
                rejected = true;
            }
            check(rejected == bool(predicate) && !journal.size());
        }

        // Register a generated scalar broadcast, then drive two dispatches
        // through the paused capture, graphics planner and journal together.
        constexpr uint64_t scalar = base + 0x2800, dst = base + 0x3000;
        constexpr uint32_t value = 0x13579bdf, vcc = 106;
        constexpr std::array<uint32_t, 9> kernel{
            0xd746u << 16, 8u | (134u << 9) | (256u << 18),
            0xf4200000u | (vcc << 6) | (4u / 2), 125u << 25,
            0xbf8c0000u | 0xc07f, (63u << 25) | (1u << 17) | (1u << 9) | vcc,
            0xe0000000u | (4u << 18) | (1u << 13), (128u << 24) | (1u << 8), 0xbf810000u};
        metadata[17] = sizeof(kernel);
        metadata[22] = 0;
        // A relocated header can own its SH table. Retain one verified
        // resource for the entire header, even when the table is read first.
        constexpr uint64_t table=header+144;
        constexpr std::array<uint32_t,20> pairs{
            0x20c,0, 0x20d,0, 0x207,64, 0x208,1, 0x209,1,
            0x216,UINT32_MAX, 0x217,UINT32_MAX, 0x228,0, 0x22a,0x42, 0x213,0x90};
        std::array<uint32_t,56> compute_header{};
        std::copy_n(metadata.begin(),24,compute_header.begin());
        compute_header[8]=table-header-32;
        compute_header[16]=sizeof(compute_header);
        compute_header[23]=pairs.size()/2;
        std::ranges::copy(pairs,compute_header.begin()+(table-header)/4);
        store(header,compute_header);
        store(code,kernel);
        services::ScopedShader compute;
        check(!compute.create(engine->memory(),slot+64,header,code,owned));
        std::array<uint8_t,sizeof(compute_header)> full{};
        engine->read(header,full);
        const auto table_packet=indirect(0xc0036300,table,pairs.size()/2);
        auto embedded_table=[&](auto packet) {
            const std::array<uint32_t,5> dispatch{0xc0031500,1,1,1,0x41};
            return capture_releases(std::array{packet,dispatch},10);
        };
        {
            auto probe_capture=embedded_table(table_packet);
            ScopedComputeProbe probe;
            capture_scoped_state(*engine,mappings,compute,desc,probe_capture,owned,nullptr,&probe);
            check(probe_capture.resources.size()==2 && exact(probe_capture,header,full) &&
                  exact(probe_capture,code,kernel) && probe.table.address==table &&
                  probe.table.bytes==sizeof(pairs) && probe.resource2==0x90 &&
                  probe.threads==std::array<uint32_t,3>{64,1,1});
            // A direct binding proves the header before the indirect reference.
            const std::array<uint32_t,5> direct_bind{0xc0037600,0x20c,uint32_t(code>>8),uint32_t(code>>40),0};
            auto second=capture_releases(std::array{direct_bind,table_packet,table_packet},15);
            capture_scoped_state(*engine,mappings,compute,desc,second,owned);
            check(second.resources.size()==2 && exact(second,header,full) && exact(second,code,kernel));
            check(std::ranges::equal(scoped_chain_table(second,table+8,16),std::span(full).subspan(152,16)));
            auto missing=[&](auto read) {
                try { read(); }
                catch (const std::runtime_error& error) {
                    check(std::string_view(error.what())=="missing_scoped_compute_range");
                    return;
                }
                throw std::runtime_error("invalid_table_range_accepted");
            };
            missing([&] {scoped_input(second,table,sizeof(pairs));});
            for (auto at : {table-8,table+4,table+sizeof(pairs)-8,UINT64_MAX-7})
                missing([&] {scoped_chain_table(second,at,16);});
            missing([&] {scoped_chain_table(second,table,0);});
            missing([&] {scoped_chain_table(second,table,12);});
        }
        auto reject_nested=[&](auto packet, std::string_view reason, bool restore=false) {
            auto capture=embedded_table(packet);
            const auto original=capture;
            auto verify=[&](uint64_t at,size_t bytes,bool executable) {
                if (restore && at==header) store(header,full);
                return owned(at,bytes,executable);
            };
            bool rejected=false;
            try { capture_scoped_state(*engine,mappings,compute,desc,capture,verify); }
            catch (const gpu::Error& e) {rejected=reason==e.reason;}
            catch (const std::runtime_error& e) {rejected=reason==e.what();}
            check(rejected && capture==original);
        };
        reject_nested(indirect(0xc0036300,table,11),"overlapping_submission_buffers");
        // Change an unrelated register after registration. Restoring it
        // during proof still leaves the original table snapshot inconsistent.
        store(table+sizeof(pairs)-4,0x91u);
        reject_nested(table_packet,"unverified_scoped_shader");
        reject_nested(table_packet,"invalid_scoped_shader_table",true);
        store(sh, std::array<uint32_t, 12>{0x20c, uint32_t(code >> 8), 0x20d, uint32_t(code >> 40),
                                          0x207, 64, 0x208, 1, 0x209, 1, 0x213, 0x90});
        store(scalar, value);
        store(labels, sentinel);
        auto page_bytes = [&] {
            std::array<uint8_t, page> bytes{};
            engine->read(base, bytes);
            return bytes;
        };
        for (uint32_t example : {4u, 3u, 2u, 1u, 0u}) {
            const auto y = example == 2 ? 2u : 1u;
            std::array<uint32_t, 43> stream{
                0xc0036300, uint32_t(sh), uint32_t(sh >> 32), 0x80000000, 6,
                0xc0087600, 0x240, uint32_t(dst), (4u << 16) | uint32_t(dst >> 32), 64, 0x14204,
                uint32_t(scalar), (16u << 16) | uint32_t(scalar >> 32), 1, 0x4dfac,
                0xc0031500, 1, 1, 1, 0x41, 0xc0031500, 1, y, 1, 0x41,
                0xc0021018, 7, 2, 0, 0xc004105c, 7, 2, 1, 13, 0,
                0xc0064900, 0x528, 0x42000000, uint32_t(labels), uint32_t(labels >> 32), 77, 0, 0};
            if (!example) stream[37] = immediate; // compute with no interrupt
            if (example == 4) {
                std::rotate(stream.begin() + 20, stream.begin() + 25, stream.begin() + 35);
            } else if (example == 3) {
                store(sh + 48, std::array<uint32_t, 2>{0x204, 1});
                stream[4] = 7;
            }
            auto capture = capture_releases(stream, stream.size());
            std::vector<ScopedDispatchState> states;
            capture_scoped_state(*engine, mappings, compute, desc, capture, owned, &states);
            const auto units = plan_scoped_graphics(capture.commands.words, dcb);
            check(states.size() == 2 && exact(capture, scalar, value) && exact(capture, code, kernel));
            const auto pristine = capture;
            auto expected = page_bytes();
            ScopedWriteSet writes(*engine, mappings, capture, desc);
            auto stage = [&] { return stage_scoped_graphics(capture, units, states, writes, [] { return tick; }); };
            if (example > 1) {
                bool failed = false;
                try { (void)stage(); }
                catch (const std::runtime_error& e) {
                    failed = std::string_view(e.what()) == (example == 2 ? "unsupported_scoped_compute_layout" : "unsupported_scoped_graphics_state");
                }
                check(failed && page_bytes() == expected && capture == pristine);
                continue;
            }
            const auto staged_frame = stage();
            check(staged_frame.handle == 7 && staged_frame.index == 2 && staged_frame.argument == 13 &&
                  staged_frame.sync.interrupt == bool(example) && staged_frame.sync.releases == 1 && page_bytes() == expected);
            writes.commit();
            std::array<uint32_t, 64> filled;
            filled.fill(value);
            const uint64_t signal = 77;
            std::memcpy(expected.data() + (dst - base), filled.data(), sizeof(filled));
            std::memcpy(expected.data() + (labels - base), &signal, sizeof(signal));
            check(page_bytes() == expected && capture == pristine);
        }
        // A chained compute prefix, render wait, draw and flip share one
        // transaction. Use the same registered broadcast kernel as above.
        constexpr std::array<uint32_t,53> chain_words{
            0xc0064900,0x528,0x60010000,uint32_t(labels),uint32_t(labels>>32),0,0,0,
            0xc0036300,uint32_t(sh),uint32_t(sh>>32),0x80000000,6,
            0xc0087600,0x240,uint32_t(dst),(4u<<16)|uint32_t(dst>>32),64,0x14204,
            uint32_t(scalar),(16u<<16)|uint32_t(scalar>>32),1,0x4dfac,
            0xc0031500,1,1,1,0x41,
            0xc0021018,7,2,0,
            0xc0027600,0x8c,5,6,0xc0012d00,3,2,
            0xc004105c,7,2,1,13,0,
            0xc0064900,0x528,0x40010000,uint32_t(labels+8),uint32_t((labels+8)>>32),77,0,0};
        constexpr std::array<uint32_t,4> parent{
            0xc0023f00,uint32_t(child),uint32_t(child>>32),0x2f300000 | uint32_t(chain_words.size())};
        {
            // Dispatch-shaped payload words are data, never a compute prefix.
            constexpr std::array<uint32_t,7> embedded{0xc0051000,0,0xc0031500,1,1,1,0x41};
            store(child,embedded);
            auto head=parent;
            head.back()=0x2f300000 | uint32_t(embedded.size());
            auto capture=capture_releases(head,head.size());
            const auto chain=resolve_scoped_chain(*engine,mappings,capture,desc);
            ScopedQueueRegisters pending;
            check(!prepare_chain_compute(*engine,mappings,compute,desc,capture,chain,pending,owned));
            check(std::ranges::none_of(pending.present,[](bool value) {return value;}));
        }
        enum class Trial { nested, bad_mask, shared_vgpr, invalid, unbound, busy, input_alias, parent_alias, draw_error, stale, success };
        for (auto trial : {Trial::bad_mask, Trial::shared_vgpr, Trial::invalid, Trial::unbound, Trial::busy, Trial::input_alias,
                           Trial::parent_alias, Trial::draw_error, Trial::stale, Trial::nested, Trial::success}) {
            auto words=chain_words;
            if (trial==Trial::nested) std::ranges::copy(table_packet,words.begin()+8);
            const bool bad_setup=trial==Trial::bad_mask || trial==Trial::shared_vgpr;
            if (bad_setup) {
                words[12]=7;
                store(sh+48,trial==Trial::bad_mask ? std::array{0x216u,0xfffffffeu} : std::array{0x228u,1u});
            }
            if (trial==Trial::invalid) words[27]=0;
            if (trial==Trial::input_alias) words[15]=uint32_t(scalar);
            if (trial==Trial::parent_alias) words[15]=uint32_t(dcb);
            store(child,words);
            store(labels,std::array{sentinel,sentinel});
            store(dst,std::array<uint32_t,64>{});
            auto capture=capture_releases(parent,parent.size());
            const auto chain=resolve_scoped_chain(*engine,mappings,capture,desc);
            const auto original=capture;
            auto expected=page_bytes();
            unsigned waits=0, draws=0;
            ScopedQueueRegisters registers;
            auto pending=registers;
            services::ScopedShader empty;
            try {
                auto prefix=prepare_chain_compute(*engine,mappings,trial==Trial::unbound ? empty : compute,
                                                  desc,capture,chain,pending,owned);
                check(prefix && exact(prefix->capture,scalar,value) && exact(prefix->capture,code,kernel));
                if (trial==Trial::nested)
                    check(prefix->capture.resources.size()==3 && exact(prefix->capture,header,full));
                ScopedWriteSet journal(*engine,mappings,prefix->capture,desc);
                auto frame=stage_scoped_chain(capture,chain,journal,[] {return tick;},
                    [&](auto span,auto& writes,uint32_t handle,uint32_t index) {
                        check(waits==1 && handle==7 && index==2 && writes.size()==2);
                        check(std::ranges::equal(span,std::span(words).subspan(32,7)));
                        check(page_bytes()==expected);
                        ++draws;
                        if (trial==Trial::draw_error) throw std::runtime_error("synthetic_draw_failure");
                    },
                    [&](uint32_t handle,uint32_t index) {
                        check(!draws && handle==7 && index==2);
                        ++waits;
                        if (trial==Trial::busy) throw std::runtime_error("scoped_render_would_block");
                    }, &*prefix);
                check(frame.handle==7 && frame.index==2 && frame.argument==13 &&
                      frame.sync.releases==2 && frame.sync.waits==1 && page_bytes()==expected);
                if (trial==Trial::stale) {
                    store(dst+252,0xffffffffu);
                    expected=page_bytes();
                }
                journal.commit();
                registers=pending;
                check((trial==Trial::success || trial==Trial::nested) && registers.present[0] && registers.words[0]==uint32_t(dst));
                std::array<uint32_t,64> filled;
                filled.fill(value);
                const std::array<uint64_t,2> signals{tick,77};
                std::memcpy(expected.data()+(dst-base),filled.data(),sizeof(filled));
                std::memcpy(expected.data()+(labels-base),signals.data(),sizeof(signals));
            } catch (const std::runtime_error& e) {
                const std::string_view error=e.what();
                check(((bad_setup || trial==Trial::invalid) && error=="unsupported_scoped_compute_prefix") ||
                      (trial==Trial::unbound && error=="unverified_scoped_shader") ||
                      (trial==Trial::busy && error=="scoped_render_would_block") ||
                      ((trial==Trial::input_alias || trial==Trial::parent_alias) && error=="scoped_write_input_alias") ||
                      (trial==Trial::draw_error && error=="synthetic_draw_failure") ||
                      (trial==Trial::stale && error=="stale_scoped_write_target"));
                check(!registers.present[0]);
            }
            check(capture==original && page_bytes()==expected);
            const bool prepared=!bad_setup && trial!=Trial::invalid && trial!=Trial::unbound;
            const bool drew=trial==Trial::draw_error || trial==Trial::stale || trial==Trial::success || trial==Trial::nested;
            check(waits==unsigned(prepared) && draws==unsigned(drew));
        }
        // A second self-contained compute dispatch after a draw must
        // stage in command order and remain private until the full commit.
        enum class Mixed { good, bad_action, alias, late_failure, stale, mask, adjacent, conflict };
        for (auto mode : {Mixed::good,Mixed::bad_action,Mixed::alias,Mixed::late_failure,Mixed::stale,
                          Mixed::mask,Mixed::adjacent,Mixed::conflict}) {
            constexpr auto other=dst+512;
            constexpr auto table_at=sh+128;
            store(table_at,mode==Mixed::mask ? std::array{0x216u,0xfffffffeu} : std::array{0x8cu,5u});
            std::array<uint32_t,77> words{};
            std::copy_n(chain_words.begin(),32,words.begin());
            std::ranges::copy(indirect(0xc0036300,table_at,1),words.begin()+32);
            std::copy_n(chain_words.begin()+36,3,words.begin()+37);
            std::copy_n(chain_words.begin()+8,20,words.begin()+40);
            words[47]=uint32_t(mode==Mixed::alias ? scalar : other);
            if (mode==Mixed::bad_action) words[59]=0x43;
            std::copy_n(chain_words.begin()+36,17,words.begin()+60);
            if (mode==Mixed::adjacent || mode==Mixed::conflict) {
                words[71]=0x20010000;
                words[72]=uint32_t(mode==Mixed::adjacent ? other-4 : other);
            }
            auto root=parent;
            root[3]=0x2f300000u | uint32_t(words.size());
            store(child,words);
            store(dst,std::array<uint32_t,64>{});
            store(other,std::array<uint32_t,64>{});
            store(labels,std::array{sentinel,sentinel});
            auto capture=capture_releases(root,root.size());
            const auto chain=resolve_scoped_chain(*engine,mappings,capture,desc);
            auto expected=page_bytes();
            ScopedQueueRegisters pending;
            unsigned draws=0;
            try {
                auto plan=prepare_chain_compute(*engine,mappings,compute,desc,capture,chain,pending,owned);
                check(plan.has_value());
                ScopedWriteSet journal(*engine,mappings,plan->capture,desc);
                auto result=stage_scoped_chain(capture,chain,journal,[] {return tick;},
                    [&](auto packets,auto& writes,uint32_t,uint32_t) {
                        check(writes.size()==2+draws && page_bytes()==expected);
                        ScopedChainState state;
                        state.instances=1;
                        reduce_chain_draw(state,pending,packets,[&](uint64_t at,size_t n) {
                            writes.protect_draw_input(at,n);
                            std::vector<uint8_t> data(n);
                            engine->read(at,data);
                            return data;
                        },[](bool ok) { if (!ok) throw std::runtime_error("bad_draw_register"); });
                        if (++draws==2 && mode==Mixed::late_failure)
                            throw std::runtime_error("synthetic_late_draw");
                    },[](auto,auto) {},&*plan);
                check(draws==2 && result.handle==7 && journal.size()==4 && pending.words[0]==uint32_t(other));
                if (mode==Mixed::stale) {
                    store(other+4,1u);
                    expected=page_bytes();
                }
                journal.commit();
                check(mode==Mixed::good || mode==Mixed::adjacent);
                std::array<uint32_t,64> filled;
                filled.fill(value);
                for (auto address : {dst,other})
                    std::memcpy(expected.data()+(address-base),filled.data(),sizeof(filled));
                const std::array<uint64_t,2> signals{tick,77};
                std::memcpy(expected.data()+(labels-base),signals.data(),8);
                if (mode==Mixed::adjacent) std::memcpy(expected.data()+(other-base-4),signals.data()+1,4);
                else std::memcpy(expected.data()+(labels-base+8),signals.data()+1,8);
            } catch (const std::runtime_error& e) {
                const std::string_view reason=e.what();
                if (mode==Mixed::good || mode==Mixed::adjacent) throw;
                check((mode==Mixed::mask && !draws && reason=="bad_draw_register") ||
                      (mode==Mixed::conflict && draws==1 && reason=="scoped_write_input_alias") ||
                      (mode==Mixed::bad_action && !draws && reason=="unsupported_scoped_compute_prefix") ||
                      (mode==Mixed::alias && draws==1 && reason=="scoped_write_input_alias") ||
                      (mode==Mixed::late_failure && draws==2 && reason=="synthetic_late_draw") ||
                      (mode==Mixed::stale && draws==2 && reason=="stale_scoped_write_target"));
            }
            check(page_bytes()==expected);
        }
    }
    {
        using namespace runtime::live_profile;
        constexpr size_t bytes = 4u << 20;
        constexpr uint64_t image = 0x50000000;
        store(slot, image);
        check(!mappings.map(*engine, {.rdi=slot, .rsi=2*bytes, .rdx=0x32, .rcx=0x10, .r8=2*page}, all, all));
        constexpr std::array<uint32_t,5> stream{0xc0031500,128,128,1,0x41};
        auto capture = capture_releases(stream, stream.size());
        const auto raw = std::bit_cast<std::array<uint8_t,16>>(
            std::array<uint32_t,4>{0x3f800000,0x3f000000,0,0x3f800000});
        capture.resources.push_back({base + 0xc00, {raw.begin(), raw.end()}});
        ScopedDispatchState state{};
        // Assemble a straight-line GFX1010 fixture from instruction fields.
        auto shift_add = [](uint32_t group, uint32_t local) {
            return group | ((128u + 3) << 9) | ((256u + local) << 18);
        };
        auto move = [](uint32_t dst, uint32_t src) {
            return (0x3fu << 25) | (dst << 17) | (1u << 9) | src;
        };
        std::array<uint32_t, 16> program{
            0xd7460000u | 4, shift_add(12, 0),
            0xf4000000u | (10u << 18) | (16u << 6) | (8u / 2), 125u << 25,
            0xd7460000u | 5, shift_add(13, 1), move(6, 14),
            0xbf8c0000u | 0xc07f, // wait for scalar loads
            move(0, 16), move(1, 17), move(2, 18), move(3, 19),
            0xf0000000u | (8u << 18) | (15u << 8) | (5u << 3), 4,
            0xbf810000u, 0xdecafbadU // inert allocation tail after S_ENDPGM
        };
        std::ranges::copy(program, state.code.begin());
        state.user = {image >> 8,0xc3800000,0xffc0ff,0xd1b00f2e,0,0x700000,0,0,
                      0xc00,0x100000 | uint32_t(base >> 32),1,0x4dfac};
        state.present.fill(true);
        state.threads = {8,8,1};
        state.resource2 = 0xb98;
        auto rejected = [](std::string_view reason, auto op) {
            try { op(); }
            catch (const std::runtime_error& e) { check(reason == e.what()); return; }
            throw std::runtime_error("expected dense store rejection");
        };
        for (unsigned i : {0u, 2u, 4u}) {
            auto bad = state;
            bad.user[i] ^= 1;
            ScopedWriteSet journal(*engine, mappings, capture, desc);
            rejected(i == 4 ? "unsupported_scoped_dense_image" : "invalid_scoped_dense_extent",
                     [&] { stage_scoped_compute(capture, bad, journal); });
        }
        {
            auto linear = state;
            linear.user[2] = 0x3fc03f; // 256 x 256
            linear.user[3] = 0xd0000f2e;
            auto grid = stream;
            grid[1] = grid[2] = 32;
            auto commands = capture_releases(grid, grid.size());
            commands.resources = capture.resources;
            ScopedWriteSet writes(*engine, mappings, commands, desc);
            stage_scoped_compute(commands, linear, writes);
            constexpr size_t extent = 256 * 256 * 4;
            std::vector<uint8_t> snapshot(extent + 4);
            engine->read(image, snapshot);
            check(std::ranges::all_of(snapshot, [](auto byte) { return byte == 0; }));
            writes.commit();
            engine->read(image, snapshot);
            constexpr uint8_t expected[]{0,128,255,255};
            for (size_t i = 0; i < extent; ++i) check(snapshot[i] == expected[i % 4]);
            check(std::ranges::all_of(std::span(snapshot).last(4), [](auto byte) { return byte == 0; }));
            engine->write(image, std::vector<uint8_t>(extent));
            linear.user[2] -= 2; // partial row with padding
            grid[1] = 31;
            store(dcb, grid);
            commands.commands.words[1] = grid[1];
            ScopedWriteSet bad(*engine, mappings, commands, desc);
            rejected("invalid_scoped_dense_extent", [&] { stage_scoped_compute(commands, linear, bad); });
            store(dcb, stream);
        }
        std::vector<uint8_t> block(bytes);
        for (bool prior : {false,true}) {
            ScopedWriteSet journal(*engine, mappings, capture, desc);
            if (prior) journal.stage_attachment(image, block);
            else stage_scoped_compute(capture, state, journal);
            rejected(prior ? "partial_scoped_write_overlap" : "scoped_write_input_alias", [&] {
                if (prior) stage_scoped_compute(capture, state, journal);
                else journal.stage_attachment(image, block);
            });
            rejected("closed_scoped_write_set", [&] { journal.commit(); });
        }
        ScopedWriteSet journal(*engine, mappings, capture, desc);
        stage_scoped_compute(capture, state, journal);
        state.user[0] = (image + bytes) >> 8;
        stage_scoped_compute(capture, state, journal);
        journal.stage(labels, raw);
        engine->read(image, block);
        check(std::ranges::all_of(block, [](auto b) { return !b; }));
        journal.commit();
        for (auto at : {image, image + bytes}) {
            engine->read(at, block);
            constexpr uint8_t expected[]{0,128,255,255};
            for (size_t i = 0; i < block.size(); ++i) check(block[i] == expected[i % 4]);
        }
        ScopedWriteSet strided(*engine, mappings, capture, desc);
        strided.stage_strided_fill(image, bytes/256, 256, std::span(raw).first(4));
        const auto before = block;
        engine->read(image, block);
        check(block == before);
        strided.commit();
        engine->read(image, block);
        for (size_t i = 0; i < block.size(); ++i)
            check(block[i] == (i%256 < 4 ? raw[i%256] : before[i]));
        ScopedWriteSet collision(*engine, mappings, capture, desc);
        collision.protect_image(image, bytes);
        rejected("scoped_write_input_alias", [&] {
            collision.stage_strided_fill(image, bytes/256, 256, std::span(raw).first(4));
        });
        rejected("closed_scoped_write_set", [&] { collision.commit(); });

        constexpr uint64_t slab = services::ScopedVm::base, tile = 65536;
        services::ScopedVm combined, split;
        store(slot, slab);
        check(!combined.reserve(engine->memory(), slot, 2*tile, 0x10, tile));
        for (uint64_t off : {0ull, 65536ull}) {
            store(slot, slab + off);
            check(!split.reserve(engine->memory(), slot, tile, 0x10, tile));
            check(!mappings.map(*engine, {.rdi=slot, .rsi=tile, .rdx=0x32, .rcx=0x10,
                                          .r8=(16u << 20) + off}, all, all));
            ScopedWriteSet denied(*engine, mappings, capture, desc, off ? &split : &combined);
            rejected("unowned_scoped_fill", [&] {
                denied.stage_strided_fill(slab, 512, 256, std::span(raw).first(4));
            });
            rejected("closed_scoped_write_set", [&] { denied.commit(); });
        }
        auto expired=combined;
        ScopedWriteSet stale_fill(*engine, mappings, capture, desc, &expired);
        stale_fill.stage_strided_fill(slab, 512, 256, std::span(raw).first(4));
        check(!expired.munmap(slab,2*tile));
        rejected("stale_scoped_copy_reservation", [&] { stale_fill.commit(); });
        std::vector<uint8_t> untouched(2*tile);
        engine->read(slab,untouched);
        check(std::ranges::all_of(untouched, [](uint8_t b){return !b;}));
        ScopedWriteSet across(*engine, mappings, capture, desc, &combined);
        across.stage_strided_fill(slab, 512, 256, std::span(raw).first(4));
        across.commit();
        std::vector<uint8_t> output(2*tile);
        engine->read(slab, output);
        for (size_t i = 0; i < output.size(); ++i)
            check(output[i] == (i%256 < 4 ? raw[i%256] : 0));
    }
    check(!engine->began_execution());
    return 0;
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
