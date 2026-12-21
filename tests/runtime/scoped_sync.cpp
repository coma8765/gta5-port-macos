#include "scoped_sync.hpp"
#include "scoped_submit.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <stdexcept>
#include <string_view>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
constexpr uint64_t page = 0x4000, slot = 0x100000, base = 0x9000000000;
constexpr uint64_t dcb = base + 0x100, descriptor = base + 0x400, labels = base + 0x800;
constexpr size_t nop = 32, dma = nop + 10, release = dma + 7, wait_tag = release + 8;
constexpr size_t acquire = wait_tag + 14;
constexpr uint64_t scratch = dcb + (nop + 2) * 4;
constexpr uint64_t tick = 0xabcdef12ffffffff, payload = 0xfedcba9876543210;
using Words = std::array<uint32_t, acquire + 8>;
static_assert(Words{}.size() == 79);

void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped_sync_test_failed");
}

constexpr uint32_t lo(uint64_t value) { return uint32_t(value); }
constexpr uint32_t hi(uint64_t value) { return uint32_t(value >> 32); }

// Keep the wait tag, WAIT_REG_MEM address and both producers in agreement
// even in the negative cases that move the whole scratch transaction.
constexpr Words mixed(uint64_t target = scratch) {
    return {
        0xc0064900, 0x06000528, 0x60000000, lo(labels), hi(labels), 0, 0, 0,
        0xc0064900, 0x06000528, 0x40000000, lo(labels+8), hi(labels+8), lo(payload), hi(payload), 0,
        0xc0064900, 0x06000528, 0x40000000, lo(labels+16), hi(labels+16), 1, 0, 0,
        0xc0064900, 0x06000528, 0x60000000, lo(labels+16), hi(labels+16), 0, 0, 0,
        0xc0081000, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0xc0055000, 0x40000000, 0, 0, lo(target), hi(target), 4,
        0xc0064900, 0x514, 0x20010000, lo(target), hi(target), 1, 0, 0,
        0xc0027904, 0x342, 0xc8010000 | hi(target), lo(target),
        0xc0053c00, 0x13, lo(target), hi(target), 1, UINT32_MAX, 0x19,
        0xc0017904, 0x342, 0xc8000000,
        0xc0065800, 0x7fc0, 0xfffffffe, 0xff, 1, 0, 0x19, 0x320
    };
}

// Observed packet controls with generated GPU addresses and label values.
// The event pairs take the place of one 8-word release, so the NOP starts
// at word 16. Both trailing releases are external to the command span.
constexpr uint64_t event_scratch = dcb + 16 * 4 + 8;
constexpr Words with_events() {
    constexpr auto target = event_scratch;
    return {
        0xc0064900, 0x06000528, 0x60000000, lo(labels), hi(labels), 0, 0, 0,
        0xc0004600, 0x407, 0xc0004600, 0x410, 0xc0004600, 0x2e, 0xc0004600, 0x2c,
        0xc0081000, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0xc0055000, 0xc0000000, 0, 0, lo(target), hi(target), 4,
        0xc0064900, 0x06000514, 0x20000000, lo(target), hi(target), 1, 0, 0,
        0xc0027904, 0x342, 0xc8010000 | hi(target), lo(target),
        0xc0053c00, 0x06000013, lo(target), hi(target), 1, UINT32_MAX, 0x19,
        0xc0017904, 0x342, 0xc8000000,
        0xc0065800, 0x7fc0, 0xfffffffe, 0xff, 1, 0, 0x19, 0x1c3e1,
        0xc0064900, 0x06000528, 0x60000000, lo(labels+8), hi(labels+8), 0, 0, 0,
        0xc0064900, 0x06000528, 0x42000000, lo(labels+16), hi(labels+16), lo(payload), hi(payload), 0
    };
}
}

int main() try {
    auto engine = cpu::unicorn();
    auto store = [&](uint64_t address, auto value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    engine->map(slot, page, 6);
    engine->protect_data(slot, page, 6);
    store(slot, base);
    services::ScopedMap mappings;
    auto all = [](uint64_t, uint64_t) { return true; };
    check(!mappings.map(*engine, {.rdi=slot, .rsi=page, .rdx=0x32, .rcx=0x10}, all, all));
    auto snapshot = [&] {
        std::array<uint8_t, page> bytes{};
        engine->read(base, bytes);
        return bytes;
    };
    unsigned samples = 0;
    auto recapture = [&] {
        constexpr uint64_t pc = 0x60000000;
        const auto ranges = runtime::read_submit_dcb(*engine, pc, {.rdi=descriptor});
        return runtime::snapshot_submission(engine->memory(), gpu::Origin::live, pc, 1, ranges);
    };
    auto prepare = [&](const Words& words, uint32_t count = 79) {
        samples = 0;
        store(labels, std::array<uint64_t, 3>{UINT64_MAX, UINT64_MAX, UINT64_MAX});
        store(dcb, words);
        store(descriptor, std::array<uint64_t, 2>{dcb, count});
        return recapture();
    };
    auto execute = [&](const gpu::SubmissionCapture& capture) {
        return execute_scoped_sync(*engine, mappings, capture, [&] { return tick + samples++; }, descriptor);
    };

    // Only the three external labels and one scratch dword may change.
    const auto capture = prepare(mixed());
    auto expected = snapshot();
    auto expect = [&](uint64_t address, auto value) {
        const auto bytes = std::bit_cast<std::array<uint8_t, sizeof(value)>>(value);
        std::copy(bytes.begin(), bytes.end(), expected.begin() + (address - base));
    };
    expect(labels, tick);
    expect(labels + 8, payload);
    expect(labels + 16, tick + 1);
    expect(scratch, uint32_t{1});
    const auto result = execute(capture);
    check(!result.interrupt && result.releases == 5 && result.dma == 1 && result.waits == 1 && result.acquires == 1);
    check(samples == 2 && snapshot() == expected && std::ranges::equal(capture.commands.words, mixed()));

    // The original snapshot is now stale. Resubmission must read back
    // the exact live prefix, including the previous scratch release.
    bool stale_rejected = false;
    try { execute(capture); }
    catch (const std::runtime_error& error) {
        stale_rejected = std::string_view(error.what()) == "stale_scoped_commands";
    }
    check(stale_rejected && samples == 2 && snapshot() == expected);
    const auto fresh = recapture();
    check(fresh.commands.words[nop + 2] == 1);
    const auto replayed = execute(fresh);
    expect(labels, tick + 2);
    expect(labels + 16, tick + 3);
    check(!replayed.interrupt && replayed.dma == 1 && replayed.releases == 5 &&
          replayed.waits == 1 && replayed.acquires == 1 && samples == 4 && snapshot() == expected);

    const auto events = prepare(with_events());
    expected = snapshot();
    expect(labels, tick);
    expect(labels + 8, tick + 1);
    expect(labels + 16, payload);
    expect(event_scratch, uint32_t{1});
    const auto completed = execute(events);
    check(completed.interrupt && completed.releases == 4 && completed.dma == 1 &&
          completed.waits == 1 && completed.acquires == 1);
    check(samples == 2 && snapshot() == expected && std::ranges::equal(events.commands.words, with_events()));

    // An interrupting release needs no preceding scratch sequence.
    Words terminal{};
    constexpr auto stream = with_events();
    std::copy_n(stream.begin() + 71, 8, terminal.begin());
    const auto single = prepare(terminal, 8);
    expected = snapshot();
    expect(labels + 16, payload);
    const auto eop = execute(single);
    check(eop.interrupt && eop.releases == 1 && !eop.dma && !eop.waits && !eop.acquires &&
          !samples && snapshot() == expected);
    std::copy_n(stream.begin() + 63, 16, terminal.begin());
    auto pair = prepare(terminal, 16);
    pair.queue_id = compute_begin + 1;
    expected = snapshot();
    expect(labels + 8, tick);
    expect(labels + 16, payload);
    const auto compute = execute(pair);
    check(compute.interrupt && compute.releases == 2 && !compute.dma && !compute.waits &&
          !compute.acquires && samples == 1 && snapshot() == expected);

    auto reject = [&](Words words, std::string_view reason, uint32_t count = 79, bool stale = false) {
        const auto candidate = prepare(words, count);
        if (stale) store(dcb + 13 * 4, 0x89abcdefu);
        const auto before = snapshot();
        try { execute(candidate); }
        catch (const std::runtime_error& error) {
            check(reason == error.what() && !samples && snapshot() == before);
            return;
        }
        throw std::runtime_error("invalid scoped sync accepted");
    };
    reject(terminal, "unsupported_scoped_submission", 8); // No EOP.
    reject(terminal, "stale_scoped_commands", 16, true);
    auto invalid = terminal;
    invalid[15] = 1;
    reject(invalid, "unsupported_scoped_submission", 16);
    invalid = terminal;
    invalid[11] = invalid[12] = 0;
    reject(invalid, "unsupported_scoped_submission", 16);
    invalid = terminal;
    invalid[11] = lo(descriptor);
    reject(invalid, "invalid_scoped_release_target", 16);
    invalid = terminal;
    std::swap_ranges(invalid.begin(), invalid.begin() + 8, invalid.begin() + 8);
    reject(invalid, "unsupported_scoped_submission", 16);
    auto contaminated = mixed();
    contaminated[nop + 2] = 2;
    reject(contaminated, "unsupported_scoped_submission");
    contaminated[nop + 2] = 1;
    contaminated[nop + 3] = 1;
    reject(contaminated, "unsupported_scoped_submission");
    contaminated[nop + 2] = 0;
    reject(contaminated, "unsupported_scoped_submission");
    reject(mixed(), "stale_scoped_commands", 79, true);
    reject(mixed(), "unsupported_scoped_submission", 78);
    for (auto address : {dcb + 8, descriptor + 8, scratch}) {
        auto words = mixed();
        words[11] = lo(address);
        words[12] = hi(address);
        reject(words, "invalid_scoped_release_target");
    }
    for (auto address : {dcb + nop * 4, dcb + dma * 4, descriptor + 8})
        reject(mixed(address), "invalid_scoped_release_target");
    for (auto index : {dma, release, wait_tag, wait_tag + 3, wait_tag + 6, wait_tag + 13, acquire}) {
        auto words = mixed();
        words[index] ^= 1;
        reject(words, "unsupported_scoped_submission");
    }
    auto mismatch = mixed();
    mismatch[wait_tag + 8] = 0; // Matches the original bytes, but not the preceding release.
    reject(mismatch, "unsatisfied_scoped_wait");
    auto event_mismatch = with_events();
    event_mismatch[41 + 8] = 0;
    reject(event_mismatch, "unsatisfied_scoped_wait");
    for (auto index : {9, 11, 13, 15, 78}) {
        auto words = with_events();
        words[index] = UINT32_MAX; // Unknown event or invalid interrupt context.
        reject(words, "unsupported_scoped_submission");
    }
    auto early_interrupt = with_events();
    std::swap_ranges(early_interrupt.begin() + 63, early_interrupt.begin() + 71, early_interrupt.begin() + 71);
    reject(early_interrupt, "unsupported_scoped_submission");
    auto late_alias = with_events();
    late_alias[71 + 3] = lo(descriptor);
    late_alias[71 + 4] = hi(descriptor);
    reject(late_alias, "invalid_scoped_release_target");

    // Rotate whole packets so every individual encoding stays well formed.
    auto reordered = mixed();
    std::rotate(reordered.begin() + dma, reordered.begin() + release, reordered.begin() + wait_tag);
    reject(reordered, "unsupported_scoped_submission");

    // A store may report failure after modifying memory. Exercise both widths
    // and the duplicate scratch address, including the failing write in undo.
    namespace detail = runtime::live_profile::scoped_detail;
    constexpr uint32_t old_word = 0x12345678;
    store(scratch, std::array<uint32_t, 2>{old_word, 0x1234abcd});
    const auto before = snapshot();
    const auto old_label = std::bit_cast<detail::ReleaseBytes>(UINT64_MAX);
    const auto old_scratch = std::bit_cast<detail::ReleaseBytes>(uint64_t{old_word});
    const std::array writes{
        detail::ReleaseWrite{labels, payload, old_label, false},
        detail::ReleaseWrite{scratch, 0, old_scratch, false},
        detail::ReleaseWrite{scratch, 1, old_scratch, false},
    };
    for (bool throws : {false, true}) {
        unsigned calls = 0;
        bool rejected = false;
        try {
            detail::publish_scoped_sync(writes, dcb, sizeof(Words), [&](uint64_t address, auto data) {
                check(data.size() == (address == scratch ? 4u : 8u));
                const auto status = engine->memory().write(address, data);
                if (++calls == 3) {
                    if (throws) throw std::runtime_error("injected_sync_error");
                    return cpu::CopyResult::protected_access;
                }
                return status;
            });
        } catch (const std::runtime_error& error) {
            rejected = std::string_view(error.what()) ==
                       (throws ? "injected_sync_error" : "scoped_release_write_failed");
        }
        check(rejected && calls == 6 && snapshot() == before);
    }
    check(!engine->began_execution());
    return 0;
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
