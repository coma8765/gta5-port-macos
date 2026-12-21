#include "scoped_register_sync.hpp"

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
    return 0;
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
