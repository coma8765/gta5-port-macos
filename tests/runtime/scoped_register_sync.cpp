#include "scoped_register_sync.hpp"
#include <utility>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("register_sync_test_failed");
}
}

int main() try {
    constexpr uint32_t base = 0x1000000, dcb = base + 0x100, label = base + 0x1000;
    constexpr uint32_t slot = 0x100000, page = 0x4000, descriptor = base + 0x3000;
    gpu::SubmissionCapture capture{};
    capture.origin = gpu::Origin::live;
    capture.queue_id = capture.sequence = 1;
    capture.submit_pc = 0x400000;
    capture.commands.address = dcb;
    auto& w = capture.commands.words;
    w = {0xc00c7600, 0x240};
    w.resize(14, 4);
    w.insert(w.end(), {0xc0107600, 0xc});
    w.resize(32, 5);
    w.insert(w.end(), {0xc0087600, 0x8c});
    w.resize(42, 6);
    w.insert(w.end(), {0xc0064900, 0x528, 0x60000000, label, 0, 0, 0, 0,
                       0xc0004600, 0x407, 0xc0004600, 0x410, 0xc0004600, 0x2e, 0xc0004600, 0x2c});
    const auto scratch = dcb + uint32_t(w.size() + 1) * 4;
    w.insert(w.end(), {
        0xc0081000, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0xc0055000, 0xc0000000, 0, 0, scratch, 0, 4,
        0xc0064900, 0x514, 0x20000000, scratch, 0, 1, 0, 0,
        0xc0027904, 0x342, 0xc8010000, scratch,
        0xc0053c00, 0x13, scratch, 0, 1, UINT32_MAX, 0x19,
        0xc0017904, 0x342, 0xc8000000,
        0xc0065800, 0x7fc0, 0xfffffffe, 0xff, 1, 0, 0x19, 0x1c3e1,
        0xc0064900, 0x528, 0x60000000, label + 8, 0, 0, 0, 0,
        0xc0064900, 0x528, 0x42000000, label + 16, 0, 42, 0, 0});
    check(matches_scoped_register_sync(capture) && !ScopedQueueRegisters::matches(capture));
    for (auto index : {1, 42, 115}) {
        auto bad = capture;
        bad.commands.words[index] = 0xc0031500;
        check(!matches_scoped_register_sync(bad));
    }
    auto engine = cpu::unicorn();
    engine->map(slot, page, 6);
    engine->write(slot, std::bit_cast<std::array<uint8_t, 8>>(uint64_t(base)));
    services::ScopedMap mappings;
    auto all = [](uint64_t, uint64_t) { return true; };
    check(!mappings.map(*engine, {.rdi=slot, .rsi=page, .rdx=0x32, .rcx=0x10}, all, all));
    auto snapshot = [&] {
        std::array<uint8_t, page> bytes{};
        engine->read(base, bytes);
        return bytes;
    };
    ScopedQueueRegisters regs;
    regs.words[15] = 77;
    regs.present[15] = true;
    auto run = [&] {
        uint64_t tick = 0;
        return execute_scoped_register_sync(*engine, mappings, capture, regs, descriptor, [&]{ return ++tick; });
    };
    auto upload = [&] {
        engine->write(dcb, std::span(reinterpret_cast<const uint8_t*>(w.data()), w.size() * 4));
    };
    for (auto index : {91, 116}) {
        auto saved = w[index];
        w[index] = index == 91 ? 2 : descriptor;
        upload();
        auto before = snapshot();
        bool failed = false;
        try { (void)run(); } catch (const std::runtime_error&) { failed = true; }
        check(failed && snapshot() == before && !regs.present[0] && !regs.pixel_present[0] &&
              !regs.vertex_present[0] && regs.words[15] == 77);
        w[index] = saved;
    }
    upload();
    auto expected = snapshot();
    const auto result = run();
    check(result.interrupt && !result.blank_flip && result.releases == 4 &&
          result.waits == 1 && result.acquires == 1 && result.dma == 1);
    check(regs.words[11] == 4 && regs.present[11] && regs.words[15] == 77 &&
          regs.pixel[15] == 5 && !regs.pixel_present[16] && regs.vertex[7] == 6);
    const std::array<uint64_t, 3> values{1, 2, 42};
    std::memcpy(expected.data() + (label - base), values.data(), sizeof(values));
    expected[scratch - base] = 1;
    check(snapshot() == expected);

    // A leading empty context list leaves the register banks unchanged.
    // Scratch addresses remain relative to the original command buffer.
    const auto sync_tail = std::vector<uint32_t>(w.begin()+42,w.end());
    w = {0xc0039f00,0,0,0x80000000,0,0xc0107600,0x240};
    w.resize(23,17);
    w.insert(w.end(),{0xc01c7600,0xc});
    w.resize(53,18);
    w.insert(w.end(),{0xc0187600,0x8c});
    w.resize(79,19);
    for (auto word : sync_tail) w.push_back(word == scratch ? scratch+37*4 : word);
    check(matches_scoped_register_sync(capture) && !ScopedQueueRegisters::matches(capture));
    for (size_t i = 0; i < 5; ++i) {
        w[i] ^= 1;
        check(!matches_scoped_register_sync(capture));
        w[i] ^= 1;
    }
    upload();
    const auto with_prefix = run();
    check(with_prefix.interrupt && with_prefix.releases == 4 && with_prefix.waits == 1 &&
          regs.words[15] == 17 && regs.pixel[27] == 18 && regs.vertex[23] == 19);
    check(snapshot()[scratch+37*4-base] == 1);

    // An inline release-only tail may restore both extended graphics banks.
    // No interrupt, scratch traffic, dispatch or draw is implied.
    auto bank = [&](uint32_t first, uint32_t count, uint32_t value) {
        w.insert(w.end(), {0xc0007600u | (count << 16), first});
        for (uint32_t i = 0; i < count; ++i) w.push_back(value + i);
    };
    auto restore = [&](uint32_t pixels, uint32_t vertices) {
        w.clear();
        bank(0x240, 12, 100);
        bank(0xc, pixels, 200);
        bank(0x8c, vertices, 300);
        w.insert(w.end(), {0xc0064900, 0x06000528, 0x60000000, label, 0, 0, 0, 0,
                           0xc0064900, 0x06000528, 0x60000000, label + 8, 0, 0, 0, 0,
                           0xc0064900, 0x06000528, 0x40000000, label + 16, 0,
                           0x76543210, 0xfedcba98, 0});
    };
    restore(32, 32);
    check(ScopedQueueRegisters::matches(capture));
    for (auto counts : {std::pair{33u,32u}, std::pair{32u,33u}}) {
        restore(counts.first, counts.second);
        check(!ScopedQueueRegisters::matches(capture));
    }
    restore(28, 24);
    check(ScopedQueueRegisters::matches(capture) && !matches_scoped_register_sync(capture));
    const auto initial = regs;
    auto same = [&](const ScopedQueueRegisters& ref) {
        return regs.words == ref.words && regs.present == ref.present &&
               regs.pixel == ref.pixel && regs.pixel_present == ref.pixel_present &&
               regs.vertex == ref.vertex && regs.vertex_present == ref.vertex_present;
    };
    constexpr uint64_t start = 0x1234567800000000ull;
    uint64_t ticks = start;
    auto release = [&] {
        return regs.execute(*engine, mappings, capture, [&]{ return ++ticks; }, descriptor);
    };
    for (bool malformed : {false, true}) {
        if (malformed) w.back() = 1;
        else w[w.size()-5] = descriptor;
        check(ScopedQueueRegisters::matches(capture) == !malformed);
        upload();
        const auto before = snapshot();
        bool failed = false;
        try { (void)release(); } catch (const std::runtime_error&) { failed = true; }
        check(failed && snapshot() == before && same(initial) && ticks == start);
        restore(28, 24);
    }
    upload();
    expected = snapshot();
    check(release() == 3 && ticks == start + 2);
    const std::array<uint64_t,3> labels{start + 1, start + 2, 0xfedcba9876543210ull};
    std::memcpy(expected.data() + (label - base), labels.data(), sizeof(labels));
    auto restored = initial;
    for (size_t i = 0; i < 12; ++i) { restored.words[i] = 100+i; restored.present[i] = true; }
    for (size_t i = 0; i < 28; ++i) { restored.pixel[i] = 200+i; restored.pixel_present[i] = true; }
    for (size_t i = 0; i < 24; ++i) { restored.vertex[i] = 300+i; restored.vertex_present[i] = true; }
    check(snapshot() == expected && same(restored));

    // A full scratch barrier can terminate in a non-interrupting qword
    // fence. Without that barrier the same releases belong to the inline path.
    w = {0xc0039f00, 0, 0, 0x80000000, 0};
    bank(0x240, 14, 400);
    bank(0xc, 12, 500);
    bank(0x8c, 8, 600);
    const auto prefix = w.size();
    const auto nop = prefix + 16; // initial timestamp and four cache events
    const auto target = dcb + uint32_t(nop + 1) * 4;
    for (auto word : sync_tail) w.push_back(word == scratch ? target : word);
    const auto last = w.size() - 8;
    w[last+2] = 0x40000000;
    w[last+5] = 0x89abcdef;
    w[last+6] = 0x12345678;
    auto plain = capture;
    auto& words = plain.commands.words;
    words.erase(words.begin()+prefix+8, words.begin()+last-8);
    check(ScopedQueueRegisters::matches(plain) && !matches_scoped_register_sync(plain));
    check(matches_scoped_register_sync(capture) && !ScopedQueueRegisters::matches(capture));

    engine->write(label + 24, std::bit_cast<std::array<uint8_t,8>>(UINT64_MAX));
    regs.present[13] = regs.pixel_present[11] = regs.vertex_present[7] = false;
    restored = regs;
    auto reject = [&](size_t index, uint32_t replacement, std::string_view reason) {
        const auto old = std::exchange(w[index], replacement);
        upload();
        const auto before = snapshot();
        bool rejected = false;
        try { (void)run(); }
        catch (const std::runtime_error& e) { rejected = e.what() == reason; }
        check(rejected && snapshot() == before && same(restored));
        w[index] = old;
    };
    reject(last-8+2, 0x42000000, "unsupported_scoped_submission");
    reject(nop+33, 2, "unsatisfied_scoped_wait");
    reject(last+3, descriptor, "scoped_write_input_alias");
    w[last+3] = 0;
    check(!matches_scoped_register_sync(capture));
    w[last+3] = label + 16;
    upload();
    expected = snapshot();
    const auto fence = run();
    check(!fence.interrupt && !fence.blank_flip && fence.releases == 4 &&
          fence.waits == 1 && fence.acquires == 1 && fence.dma == 1);
    const std::array<uint64_t,3> published{1, 2, 0x1234567889abcdefull};
    std::memcpy(expected.data() + (label - base), published.data(), sizeof(published));
    expected[target-base] = 1;
    restored.present[13] = restored.pixel_present[11] = restored.vertex_present[7] = true;
    for (size_t i = 0; i < 14; ++i) restored.words[i] = 400+i;
    for (size_t i = 0; i < 12; ++i) restored.pixel[i] = 500+i;
    for (size_t i = 0; i < 8; ++i) restored.vertex[i] = 600+i;
    check(snapshot() == expected && same(restored));
    return 0;
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
