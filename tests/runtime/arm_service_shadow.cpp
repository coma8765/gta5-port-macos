#include "runtime/arm_service_shadow.hpp"
#include <stdexcept>

using namespace ps5;
using namespace ps5::runtime;

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("service shadow check failed");
}

constexpr unsigned thread = 2;
constexpr uint64_t slot = 8, target = 128;
struct Source final : cpu::NativeServiceText {
    mutable unsigned begins{}, observations{}, verifications{};
    bool accept{true};
    Continuation view{true, true, true, true, true, 0x80000000, 0x3f800000, 1};
    uint64_t expected = 0x80000000;
    unsigned width = 4;
    void begin_observation(unsigned id, const cpu::Exit& trap) const override {
        check(id == thread && trap.reason == cpu::Reason::service);
        ++begins;
    }
    Continuation observe_service(unsigned id, const cpu::Exit&, uint64_t s, uint64_t ret) const override {
        check(id == thread && s == slot && ret == target && observations < begins);
        ++observations;
        return view;
    }
    bool verify_service(unsigned id, const Continuation& witness, const cpu::Exit&,
                        uint64_t bits, unsigned bytes) const override {
        ++verifications;
        return accept && id == thread && witness == view && bits == expected && bytes == width;
    }
    uint64_t service_text_epoch() const override { throw 1; }
    bool read_service_text(uint64_t, std::span<uint8_t>) override { throw 1; }
    bool read_service_operand(uint64_t, std::span<uint8_t>) override { throw 1; }
};

struct Profile {
    unsigned reads{}, writes{};
    std::array<float, 2> scalar_args(unsigned) { ++reads; return {-0.0f, 1.0f}; }
    double double_arg(unsigned, unsigned i) { ++reads; return i ? 1.0 : -0.0; }
    void set_scalar_result(unsigned, float) { ++writes; }
    void set_double_result(unsigned, double) { ++writes; }
};

struct Case {
    Source source;
    Profile profile;
    ArmServiceShadow shadow{&source};
    ArmServiceShadow::Access<Profile> io{profile, shadow};
    DynamicImport import{nullptr, Service::sinf, 0, true, true, true};
    cpu::Exit trap{cpu::Reason::service, {17, 40, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10}, "int3", 16};
    cpu::Exit stop{cpu::Reason::stopped, {target, 48, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10}, {}};
    ArmServiceShadow::Progress after{11, 21, 31, 41};
    void start(std::optional<services::MathOp> math = std::nullopt) {
        check(shadow.enter(import, true, false, thread, trap));
        shadow.guarded(*import.service, math, thread, trap, slot, target, {10, 20, 30, 40});
    }
    void double_call(std::optional<services::MathOp> math, bool read_second) {
        import.service = math ? Service::scalar_math : Service::ldexp;
        source.width = 8;
        source.view.xmm0 = source.expected = std::bit_cast<uint64_t>(-0.0);
        source.view.xmm1 = std::bit_cast<uint64_t>(1.0);
        start(math);
        if (read_second) check(io.double_arg(thread, 1) == 1.0);
        io.set_double_result(thread, io.double_arg(thread));
        finish();
    }
    void invoke() { io.set_scalar_result(thread, io.scalar_args(thread)[0]); }
    void finish(unsigned owner = thread, bool ok = true) { shadow.finish(owner, stop, after, ok); }
};
}

int main() {
    Case a;
    ArmServiceShadow disabled(nullptr);
    check(!disabled.enter(a.import, true, false, thread, a.trap));
    check(!a.shadow.enter(a.import, false, false, thread, a.trap));
    check(!a.shadow.enter(a.import, true, true, thread, a.trap));
    for (auto service : {Service::float_math, Service::copy, Service::draw_auto}) {
        auto rejected = a.import;
        rejected.service = service;
        check(!a.shadow.enter(rejected, true, false, thread, a.trap));
    }
    check(!a.source.begins);
    a.start();
    a.invoke();
    a.finish();
    a.finish(); // A stopped event cannot be credited twice.
    const auto& c = a.shadow.counts;
    check(a.profile.reads == 1 && a.profile.writes == 1 && a.source.verifications == 1);
    check(c.entered == 1 && c.guarded == 1 && c.eligible == 1 && c.pending == 1 &&
          c.matched == 1 && c.matched_pending == 1 && !c.mismatches);
    a.shadow.frame(1);
    check(!c.entered && !c.eligible && !c.matched);

    Case b;
    b.source.view.gpu_pending = false;
    b.double_call(services::MathOp::pow, true);
    check(b.shadow.counts.matched == 1 && !b.shadow.counts.pending);
    check(b.profile.reads == 2 && b.profile.writes == 1);

    for (auto op : {services::MathOp::log, services::MathOp::exp, services::MathOp::sin, services::MathOp::cos}) {
        Case unary;
        unary.double_call(op, false);
        check(unary.shadow.counts.matched == 1 && unary.profile.reads == 1);
    }
    Case ldexp;
    ldexp.double_call(std::nullopt, false);
    check(ldexp.shadow.counts.matched == 1 && ldexp.profile.reads == 1);

    for (auto field : {&Source::Continuation::resident, &Source::Continuation::charged,
                       &Source::Continuation::operands, &Source::Continuation::eligible}) {
        Case d;
        d.source.view.*field = false;
        d.start();
        d.invoke();
        d.finish();
        const auto& r = d.shadow.counts;
        check(r.guarded == 1 && r.owner_declines + r.charge_declines + r.operand_declines +
              r.other_declines == 1 && !r.eligible && !r.matched && !d.source.verifications);
        check(d.profile.reads == 1 && d.profile.writes == 1);
    }
    Case miss;
    miss.start();
    miss.invoke();
    --miss.after.returns;
    miss.finish();
    check(miss.shadow.counts.ret_declines == 1 && !miss.source.verifications);

    auto reject = [](auto corrupt) {
        Case d;
        corrupt(d);
        check(d.shadow.counts.mismatches == 1 && !d.shadow.counts.matched);
    };
    for (auto field : {&cpu::Registers::rip, &cpu::Registers::rsp, &cpu::Registers::fs, &cpu::Registers::rax,
                       &cpu::Registers::rdi, &cpu::Registers::r11, &cpu::Registers::rsi, &cpu::Registers::rdx,
                       &cpu::Registers::rcx, &cpu::Registers::r8, &cpu::Registers::r9, &cpu::Registers::rbp})
        reject([&](Case& d) { d.start(); d.invoke(); ++(d.stop.state.*field); d.finish(); });
    // Constant captured result bits isolate the input contract.
    reject([](Case& d) { d.double_call(services::MathOp::pow, false); });
    reject([](Case& d) { d.double_call(services::MathOp::sin, true); });
    reject([](Case& d) { d.double_call(std::nullopt, true); });
    using P = ArmServiceShadow::Progress;
    for (auto field : {&P::ticks, &P::handlers, &P::continuations, &P::returns})
        reject([&](Case& d) { d.start(); d.invoke(); ++(d.after.*field); d.finish(); });
    reject([](Case& d) { d.source.view.xmm0 = 0; d.start(); d.invoke(); d.finish(); });
    reject([](Case& d) { d.source.view.xmm1 = 0; d.start(); d.invoke(); d.finish(); });
    reject([](Case& d) { d.source.expected = 0; d.start(); d.invoke(); d.finish(); });
    reject([](Case& d) { d.source.accept = false; d.start(); d.invoke(); d.finish(); });
    reject([](Case& d) { d.start(); d.invoke(); d.invoke(); d.finish(); });
    reject([](Case& d) { d.start(); d.finish(); });
    reject([](Case& d) { d.start(); d.invoke(); d.finish(thread, false); });
    reject([](Case& d) { d.start(); d.invoke(); d.finish(thread + 1); });
    reject([](Case& d) { d.start(); d.invoke(); d.stop.fault_address = 1; d.finish(); });
}
