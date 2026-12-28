#include "checkpoint/archive.hpp"
#include "scoped_queue.hpp"

#include <cstdlib>
#include <utility>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("register_sync_test_failed");
}

struct File {
    char path[32] = "scoped-registers-XXXXXX";
    File() {
        const int fd = mkstemp(path);
        check(fd >= 0 && close(fd) == 0 && unlink(path) == 0);
    }
    ~File() { std::remove(path); }
};

void checkpoints() {
    for (bool first : {false, true}) {
        File old, current;
        ScopedQueueRegisters regs;
        regs.present[0] = first;
        regs.present[15] = true;
        std::array<uint32_t, 20> ps{};
        std::array<uint32_t, 8> vs{};
        std::array<bool, 20> ps_set{};
        std::array<bool, 8> vs_set{};
        ps.back() = 91;
        ps_set.back() = vs_set.back() = true;
        uint32_t tail = 44;
        checkpoint::Archive{}.save(old.path, {}, [&](auto& ar) {
            ar(regs.words, regs.present, ps, ps_set, vs, vs_set, tail);
        });
        auto restore = [&](const File& file) {
            tail = 0;
            checkpoint::Archive{}.load(file.path, {}, [&](auto& ar) { ar(regs, tail); });
            check(tail == 44 && regs.present[0] == first && regs.present[15]);
            check(regs.pixel_present[19] && regs.pixel[19] == 91 &&
                  regs.vertex_present[7] && !regs.vertex[7]);
        };
        regs.pixel_present.fill(true);
        regs.vertex.fill(17);
        regs.present[0] = !first;
        regs.present[15] = false;
        restore(old);
        check(!regs.pixel_present[20] && !regs.vertex_present[8] && !regs.vertex[31]);
        regs.vertex_present[31] = regs.pixel_present[31] = true;
        regs.vertex[31] = 88;
        checkpoint::Archive{}.save(current.path, {}, [&](auto& ar) { ar(regs, tail); });
        regs = {};
        restore(current);
        check(regs.vertex_present[31] && regs.vertex[31] == 88 &&
              regs.pixel_present[31] && !regs.pixel[31]);
    }
    File bad;
    ScopedQueueRegisters regs;
    uint8_t tag = 3;
    checkpoint::Archive{}.save(bad.path, {}, [&](auto& ar) { ar(regs.words, tag); });
    try {
        checkpoint::Archive{}.load(bad.path, {}, [&](auto& ar) { ar(regs); });
    } catch (const std::runtime_error& e) {
        check(std::string_view(e.what()) == "checkpoint_invalid_queue_registers");
        return;
    }
    check(false);
}
}

int main() try {
    checkpoints();
    constexpr uint32_t base = 0x1000000, dcb = base + 0x100, label = base + 0x1000;
    constexpr uint32_t slot = 0x100000, page = 0x4000, descriptor = base + 0x3000;
    gpu::SubmissionCapture capture{};
    capture.origin = gpu::Origin::live;
    capture.queue_id = capture.sequence = 1;
    capture.submit_pc = 0x400000;
    capture.commands.address = dcb;
    auto& w = capture.commands.words;
    // An inline release-only tail may restore both extended graphics banks.
    // No interrupt, scratch traffic, dispatch or draw is implied.
    auto restore = [&](uint32_t pixels, uint32_t vertices) {
        w.clear();
        auto bank = [&](uint32_t first, uint32_t count, uint32_t value) {
            w.insert(w.end(), {0xc0007600u | (count << 16), first});
            for (uint32_t i = 0; i < count; ++i) w.push_back(value + i);
        };
        bank(0x240, 12, 100);
        bank(0xc, pixels, 200);
        bank(0x8c, vertices, 300);
        w.insert(w.end(), {0xc0064900, 0x06000528, 0x60000000, label, 0, 0, 0, 0,
                           0xc0064900, 0x06000528, 0x60000000, label + 8, 0, 0, 0, 0,
                           0xc0064900, 0x06000528, 0x40000000, label + 16, 0,
                           0x76543210, 0xfedcba98, 0});
    };
    for (auto pixels : {30u, 32u}) {
        restore(pixels, 32);
        for (bool fresh : {false, true})
            check(scoped_queue_work(capture, fresh) == ScopedQueueWork::registers);
    }
    for (auto counts : {std::pair{33u,32u}, std::pair{32u,33u}}) {
        restore(counts.first, counts.second);
        check(!ScopedQueueRegisters::matches(capture));
    }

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

    // A null CX prefix preserves the original command-relative scratch offsets.
    w.insert(w.begin(), {0xc0039f00, 0, 0, 0x80000000, 0});
    for (auto& word : w) if (word == scratch) word += 20;
    check(matches_scoped_register_sync(capture) && !ScopedQueueRegisters::matches(capture));
    for (size_t i = 0; i < 5; ++i) {
        w[i] ^= 1;
        check(!matches_scoped_register_sync(capture));
        w[i] ^= 1;
    }
    upload();
    const auto prefixed = run();
    check(prefixed.interrupt && prefixed.releases == 4 && prefixed.waits == 1 &&
          snapshot()[scratch+20-base] == 1 && regs.words[15] == 77);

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
    return 0;
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
