#include "runtime/arm_service_probe.hpp"
#include <stdexcept>

using namespace ps5::runtime;

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("service probe check failed");
}

struct Paused final : ps5::cpu::NativeServiceText {
    mutable unsigned snapshots{};
    Snapshot state{true, true, false};
    Snapshot service_snapshot(unsigned thread) const override {
        check(thread == 3);
        ++snapshots;
        return state;
    }
    uint64_t service_text_epoch() const override { throw 1; }
    bool read_service_text(uint64_t, std::span<uint8_t>) override { throw 1; }
    bool read_service_operand(uint64_t, std::span<uint8_t>) override { throw 1; }
};
}

int main() {
    Paused paused;
    DynamicImport import{nullptr, Service::sinf, 0, true, true, true};
    unsigned returns{}, invokes{};
    ArmServiceProbe off(nullptr);
    off.draining = true;
    auto success = [&]() -> std::optional<bool> {
        ++invokes;
        ++returns;
        return true;
    };
    check(off.call(import, 3, false, returns, success) == true);
    check(!off.counts.calls && !paused.snapshots && invokes == 1);

    ArmServiceProbe probe(&paused);
    const auto& c = probe.counts;
    auto call = [&](bool trace = false) {
        const auto saved = invokes;
        check(probe.call(import, 3, trace, returns, success) == true);
        check(invokes == saved + 1);
    };
    call(); // Outer checkpoint, not the ordinary drain.
    probe.draining = true;
    import.ordinary = false;
    call();
    import.ordinary = true;
    import.matches = false;
    call();
    import.matches = true;
    check(c.calls == 3 && c.checked == 3 && !c.drain && !paused.snapshots);
    for (const auto result : {std::optional<bool>{}, std::optional<bool>{false}}) {
        const auto saved = invokes;
        check(probe.call(import, 3, false, returns, [&] { ++invokes; return result; }) == result);
        check(invokes == saved + 1);
    }
    try {
        probe.call(import, 3, false, returns, []() -> std::optional<bool> { throw 2; });
        check(false);
    } catch (int code) { check(code == 2); }
    check(c.calls == 3 && !c.drain);
    for (unsigned delta : {0u, 2u}) {
        check(probe.call(import, 3, false, returns, [&]() -> std::optional<bool> {
            returns += delta;
            return true;
        }) == true);
    }
    check(c.calls == 5 && c.checked == 3 && !c.drain);

    paused.state = {false, true, true};
    call();
    paused.state = {true, false, true};
    call();
    check(c.drain == 2 && c.owner == 1 && c.banks == 0 && c.pending == 0);
    paused.state = {true, true, true};
    check(probe.call(import, 3, false, returns, [&] {
        paused.state = {}; // A service can retire a fence. Record the state at entry.
        return success();
    }) == true);
    check(c.banks == 1 && c.pending == 1 && c.math == 1 && c.math_pending == 1);
    paused.state = {true, true, false};
    call(true);
    import.service = Service::float_math;
    call();
    import.service = Service::copy;
    import.scalar = false;
    call();
    check(c.banks == 4 && c.pending == 1 && c.math == 1);
    import.service = Service::powf;
    import.scalar = true;
    call();
    check(c.math == 2 && c.math_pending == 1);
    probe.frame(1);
    check(!c.calls && !c.checked && !c.drain && !c.owner && !c.banks && !c.pending &&
          !c.math && !c.math_pending);
}
