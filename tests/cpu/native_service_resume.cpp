// Exercise both sides of a checked service RET, including the next dispatch.
#include "cpu/native_service_text.hpp"
#include "runtime/direct_service_calls.hpp"
#include <bit>
#include <cmath>
#include <cfenv>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
using namespace ps5::cpu;
using namespace ps5::runtime;
using Clock = std::chrono::steady_clock;
constexpr auto deadline = Clock::time_point::max();
constexpr uint64_t code = 0x1700000, stub = code+128, add = code+36;
constexpr uint64_t data = code+16384, slot = data+4096, stack = data+16384;
// tests/cpu/fex_regions_aot.py IMAGE. Enter at ADD/RET, then alternate
// INT3/C3 and ADD/RET using a prefilled stack. No stack rewrites per trip.
constexpr uint8_t image[]{
    0xe8,16,0,0,0, 0x48,0x83,0xc6,4, 0x48,0x83,0xc7,4, 0x83,0xe9,1, 0x75,0xee,
    0xcc,0xcc,0xcc, 0x8b,0x16, 0xe8,3,0,0,0, 0x89,7,0xc3,
    0x83,0xfa,0,0x74,3, 1,0xd0,0xc3, 0x83,0xf0,0x55,0xc3};

void check(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}
bool same(const Registers& a, const Registers& b) {
    using Words = std::array<uint64_t,12>;
    return std::bit_cast<Words>(a) == std::bit_cast<Words>(b);
}

enum class Case { normal, single, flags, disjoint, fenced, bare, unarmed, owner, forged,
                  refused, write, text, permissions, new_fence, spill, interrupt, budget, cancel,
                  changed_r11, same_rax, new_scalar, new_double, service_stop, rounding, sticky };

void trial(Case kind, bool enabled, bool bench = false) {
    using enum Case;
    constexpr unsigned warm = 4096, count = 65536;
    const auto trips = bench ? warm+count : 1u;
    const auto target = kind == flags ? code+34 : add;
    unsigned joins = 0;
    auto engine = fexcore();
    enable_native_instruction_guard(*engine);
    auto* source = native_service_text(*engine);
    check(source && !source->math_resume_hits(), "missing native fixture or stale hits");
    DirectServiceCalls reads(*engine,code,code+8192);
    engine->map(code,8192,5);
    engine->map(data,16384,6);
    engine->protect_data(data,16384,6);
    engine->write(code,image);
    engine->write(stub,std::array<uint8_t,2>{0xcc,0xc3});
    auto put = [&](uint64_t at, uint64_t value) {
        engine->write(at,std::bit_cast<std::array<uint8_t,8>>(value));
    };
    put(slot,stub);
    std::vector<uint64_t> words;
    words.reserve(2*(trips+1));
    for (unsigned i=0; i<=trips; ++i) {
        words.push_back(stub);
        words.push_back(target);
    }
    const auto bytes = words.size()*sizeof(uint64_t);
    engine->map(stack,(bytes+4095)&~size_t{4095},6);
    engine->write(stack,{reinterpret_cast<const uint8_t*>(words.data()),bytes});
    Registers expected{.rip=add,.rsp=stack,.rax=5,.rdi=7,.r11=9,.rsi=11,.rdx=3,
                       .rcx=13,.r8=15,.r9=17,.rbp=19};
    if (kind == bare) { expected.rip = stub; expected.rsp += 8; }
    if (kind == flags) expected.rax = 0xfffffffd;
    auto entry = expected;
    if (kind == sticky) {
        // LDMXCSR [RIP+5], JMP ADD. Stop at the generated entry so the
        // service predecessor belongs to a fresh, native-only quantum.
        entry.rip = code+512;
        const int32_t rel = -488; // ADD is at +36, next RIP is +524.
        const auto disp = std::bit_cast<std::array<uint8_t,4>>(rel);
        const uint8_t prologue[]{0x0f,0xae,0x15,5,0,0,0,0xe9,disp[0],disp[1],disp[2],disp[3],
                                 0xa1,0x1f,0,0};
        engine->write(entry.rip,prologue);
    }
    const auto id = engine->create(entry);
    if (kind == sticky) {
        const auto stop = engine->run(id,64,deadline,add);
        check(stop.reason == Reason::stopped && same(stop.state,expected) &&
              engine->jump_state(id).mxcsr == 0x1fa1,"initialize sticky flags");
    }
    const auto other = kind == interrupt || kind == owner
        ? engine->create({.rip=stub,.rsp=stack+8,.rax=42}) : id;
    double xmm = 1.25;
    engine->set_double_result(id,xmm);
    auto defer = [&] {
        const GpuWriteRange range{kind == fenced ? slot : data+8192,8};
        check(engine->defer_gpu_writes({&range,1},[&] {
            ++joins;
            if (kind == fenced) put(slot,stub+1);
        }),"GPU fence");
    };
    if (kind == disjoint || kind == fenced) defer();
    auto next = [&] {
        const auto pc = expected.rip;
        auto out = engine->run(id,64,deadline);
        if (pc != stub) {
            // At +34 JE consumes the preceding ADD's ZF across the service.
            expected.rax = pc == code+34 ? 0x55 : uint32_t(expected.rax+expected.rdx);
            expected.rsp += 8;
        }
        expected.rip = stub+1;
        check(out.reason == Reason::service && out.detail == "int3" && !out.fault_address &&
              out.trap_pc == stub && same(out.state,expected) && !joins,"next trap state");
        return out;
    };
    const int rounding_mode = std::fegetround();
    if (kind == rounding) check(!std::fesetround(FE_DOWNWARD),"change host FP mode");
    auto trap = next();
    if (kind == rounding) check(!std::fesetround(rounding_mode),"restore host FP mode");
    Clock::time_point start{};
    uint64_t warm_hits = 0;
    for (unsigned i=0; i<trips; ++i) {
        if (bench && i == warm) {
            warm_hits = source->math_resume_hits();
            check(warm_hits == (enabled ? warm : 0),"warm hits");
            start = Clock::now();
        }
        check(service_guard::stack_word(reads,trap.state.rsp) == target,"stack");
        if (kind == fenced) {
            std::array<uint8_t,8> value{};
            check(!source->read_service_operand(slot,value) && !joins,"fenced fast read");
            check(!service_guard::slot_and_stub(reads,slot,stub) && joins == 1 &&
                  !source->math_resume_hits(),"stale guarded slot");
            return;
        }
        check(service_guard::slot_and_stub(reads,slot,stub) && !joins,"dynamic guards");
        if (kind == forged) {
            auto fake = trap;
            ++fake.state.r11;
            source->arm_math_resume(id,fake);
        } else if (kind != unarmed && (!bench || enabled)) {
            source->arm_math_resume(kind == owner ? other : id,trap);
        }
        if (kind == single) {
            check(engine->scalar_args(id)[0] == 0.0f,"single argument");
            engine->set_scalar_result(id,-0.0f);
            xmm = std::bit_cast<double>(std::bit_cast<uint64_t>(xmm) | 0x80000000ULL);
        } else {
            const auto arg = engine->double_arg(id);
            check(arg == xmm,"double argument");
            xmm = std::sin(arg);
            engine->set_double_result(id,xmm);
        }
        engine->set_rax(id,trap.state.rax);
        if (kind == write) put(slot,stub+1);
        if (kind == permissions) engine->protect_data(data,16384,4);
        if (kind == new_fence) defer();
        if (kind == refused)
            check(!engine->try_checked_service_ret(id,64,deadline,target+1,trap),"bad RET accepted");
        const auto committed = engine->try_checked_service_ret(id,64,deadline,target,trap);
        expected.rip = target;
        expected.rsp += 8;
        check(committed && committed->reason == Reason::stopped && same(committed->state,expected)
              && !joins,"checked RET state");
        if (!bench) check(!source->math_resume_hits(),"hit before dispatch");
        if (kind == changed_r11) {
            expected.r11 ^= 1;
            engine->set_r11(id,expected.r11);
        }
        // Even a bit-identical write after the commit consumes the proof.
        if (kind == same_rax) engine->set_rax(id,expected.rax);
        if (kind == new_scalar) {
            engine->set_scalar_result(id,-0.0f);
            xmm = std::bit_cast<double>((std::bit_cast<uint64_t>(xmm) & 0xffffffff00000000ULL)
                                        | 0x80000000ULL);
        }
        if (kind == new_double) {
            xmm = -3.25;
            engine->set_double_result(id,xmm);
        }
        if (kind == service_stop) engine->set_service_stop(id,code+39); // disjoint XOR path
        if (kind == text) engine->write(add,std::array<uint8_t,1>{1});
        if (kind == spill) (void)engine->jump_state(id);
        if (kind == interrupt) {
            auto worker = engine->run(other,64,deadline);
            check(worker.reason == Reason::service && worker.state.rax == 42 &&
                  !source->math_resume_hits(),"worker consumed resume");
        }
        if (kind == budget || kind == cancel) {
            if (kind == cancel) engine->cancel();
            auto stopped = engine->run(id,kind == budget ? 0 : 64,deadline);
            check(stopped.reason == (kind == budget ? Reason::budget : Reason::cancelled) &&
                  same(stopped.state,expected) && !source->math_resume_hits(),"interrupted resume");
            if (kind == cancel) return;
        }
        trap = next();
    }
    const auto elapsed = bench ? (Clock::now()-start) : Clock::duration{};
    check(std::bit_cast<uint64_t>(engine->double_arg(id)) == std::bit_cast<uint64_t>(xmm),
          "result bits at next trap");
    const bool hit = enabled && (kind == normal || kind == single || kind == flags || kind == disjoint || kind == sticky);
    const auto hits = source->math_resume_hits();
    check(hits == (hit ? trips : 0),"resume hit count");
    if (kind == sticky) check(engine->jump_state(id).mxcsr == 0x1fa1,"lost guest sticky flags");
    engine->finish_gpu_writes();
    check(joins == unsigned(kind == disjoint || kind == new_fence),"GPU publication count");
    if (bench) {
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
        std::printf("ARM_RESUME_BENCH enabled=%d trips=%u hits=%u elapsed_ns=%lld ns_per_trip=%.3f\n",
                    int(enabled),count,unsigned(hits-warm_hits),static_cast<long long>(ns),double(ns)/count);
    }
}
}

int main(int argc, char** argv) try {
    const std::string_view option = argc > 1 ? argv[1] : "";
    const char* mode = std::getenv("PS5_EXPERIMENT_ARM_SERVICE_RESUME");
    const bool enabled = mode && std::string_view(mode) == "1";
    check(argc <= 2 && mode && (enabled || std::string_view(mode) == "0"),"explicit mode required");
    // Keep one disjoint GPU submission pending across warmup and all timed
    // calls. Each next trap requires zero joins, then finish must join once.
    if (option == "--bench-pending") trial(Case::disjoint,enabled,true);
    else if (option == "--bench") trial(Case::normal,enabled,true);
    else {
        check(option == (enabled ? "" : "--off"),"mode mismatch");
        for (auto c : {Case::normal, Case::single, Case::flags, Case::disjoint, Case::fenced,
                       Case::bare, Case::unarmed, Case::owner, Case::forged, Case::refused,
                       Case::write, Case::text, Case::permissions, Case::new_fence, Case::spill,
                       Case::interrupt, Case::budget, Case::cancel, Case::changed_r11,
                       Case::same_rax, Case::new_scalar, Case::new_double, Case::service_stop, Case::rounding, Case::sticky}) {
            try { trial(c,enabled); }
            catch (...) {
                std::fprintf(stderr,"native_service_resume case=%u\n",unsigned(c));
                throw;
            }
        }
    }
} catch (const std::exception& e) {
    std::fprintf(stderr,"native_service_resume %s\n",e.what());
    return 1;
}
