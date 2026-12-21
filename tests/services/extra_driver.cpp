#include "services/extra_driver.hpp"

using namespace ps5;

namespace {
struct NoAccess : cpu::GuestMemory {
    cpu::CopyResult read(uint64_t, std::span<uint8_t>) override { throw std::logic_error("driver read"); }
    cpu::CopyResult write(uint64_t, std::span<const uint8_t>) override { throw std::logic_error("driver write"); }
};
void check(bool ok) {
    if (!ok) throw std::runtime_error("extra driver result");
}
}

int main() {
    NoAccess memory;
    services::ExtraDriver driver, other;
    static_assert(services::extra_driver_nids.size() == 24);
    auto expect = [&](std::string_view nid, uint64_t result, uint64_t id = 0, uint64_t stream = 0) {
        check(std::ranges::count(services::extra_driver_nids, nid) == 1);
        check(driver.call(nid, memory, {.rdi = id, .rsi = stream}) == result);
    };
    for (auto nid : {"SCoAN5fYlUM", "mXn+K9E-wOA", "LepGrgk77sM", "5l3IfCFJxBs", "ZLJk9r2+2Aw",
                     "NghWEUXp1qM", "VOMSpd9+vxU", "W5z4eZrjEas", "rI9lNAXPMIw", "M9yBzRKkjPc",
                     "ls4jfY576lw", "emP3ckeS2uo", "F0Y42t-3e18", "pWLG7WOpVcw"})
        expect(nid, 0x8a6c9018u, 0x1000, 0x2000);
    for (auto nid : {"ICaGtkEIXTk", "WHIOMbb+iIU", "chJWZcNSzjk", "+iAOE3jCnkk", "8F5j7U-Bq6s"})
        expect(nid, 0x8a6c1000u, 0x1000);
    expect("qspAL8bgcBY", 0);
    expect("rJUyMrDdxJg", 1);
    expect("U9ueyEhSkF4", 0, 42);
    constexpr auto add = "3AyTaWcF-H8", remove = "n5ElQVYsU1A";
    for (uint32_t id : {0u, 32u, UINT32_MAX}) {
        expect(add, 0x8a6c0033u, id);
        expect(remove, 0x8a6c0033u, id);
        check(!driver.registered(id));
    }
    expect(add, 0x8a6c0035u, 1);
    expect(remove, 0x8a6c003au, 1);
    expect(add, 0, 0x100000001ULL, 0x100000000ULL);
    expect(add, 0x8a6c0033u, 1);
    expect(add, 0, 31, 1);
    check(driver.registered(31) && driver.registered(1) && !other.registered(31));
    uint32_t state{};
    auto save = [&](uint32_t bits) { state = bits; };
    auto load = [&](uint32_t& bits) { bits = state; };
    driver.checkpoint(save);
    other.checkpoint(load);
    expect(remove, 0, 31);
    expect(remove, 0x8a6c003au, 31);
    check(driver.registered(1) && !driver.registered(31) && other.registered(31));
    try {
        (void)driver.call("HF3YllT3mXU", memory, {}); // SubmitMultiAcbs remains unsupported.
    } catch (const std::runtime_error& error) {
        if (std::string_view(error.what()) == "unsupported_agc_driver_call") return 0;
        throw;
    }
    throw std::runtime_error("incorrect submission claim");
}
