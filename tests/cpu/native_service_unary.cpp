#include "runtime/direct_service_calls.hpp"
#include "runtime/service_profile.hpp"
#include "services/scalar_math.hpp"
#include <bit>
#include <cstdio>
#include <cstring>
#include <limits>

using namespace ps5;
namespace {
using Clock = std::chrono::steady_clock;
constexpr auto limit = Clock::time_point::max();
constexpr char option[] = "PS5_EXPERIMENT_ARM_RESIDENT_UNARY";
void check(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}

// Generated ADD/RET fixture, preceded by two full vector loads. The JE
// following the service consumes ADD's ZF and branches to XOR + RET.
constexpr uint64_t code = 0x1700000, add = code+36, target = code+34, stub = code+128;
constexpr uint64_t load = code+256, store = code+384, data = code+16384, slot = data+4096;
constexpr uint8_t image[]{
    0xe8,16,0,0,0, 0x48,0x83,0xc6,4, 0x48,0x83,0xc7,4, 0x83,0xe9,1, 0x75,0xee,
    0xcc,0xcc,0xcc, 0x8b,0x16, 0xe8,3,0,0,0, 0x89,7,0xc3,
    0x83,0xfa,0,0x74,3, 1,0xd0,0xc3, 0x83,0xf0,0x55,0xc3};
constexpr uint8_t setup[]{
    0xc5,0xfe,0x6f,7, 0xc5,0xfe,0x6f,0x4f,32, // vmovdqu ymm0/1
    0x0f,0xae,0x97,128,0,0,0, 0xc3};          // ldmxcsr, ret
constexpr uint8_t save[]{
    0xc5,0xfe,0x7f,0x47,64, 0xc5,0xfe,0x7f,0x4f,96,
    0x0f,0xae,0x9f,132,0,0,0, 0xcc};

enum class Mode { plain, enabled, pending, spill, worker, cancel, error, timing, eager, budget, fenced };

void trial(Mode mode, float arg, bool sine) {
    using enum Mode;
    setenv(option, mode == plain ? "0" : "1", 1);
    setenv("PS5_FEX_TIMING", mode == timing ? "1" : "0", 1);
    setenv("PS5_FEX_LAZY_STATE", mode == eager ? "0" : "1", 1);
    unsigned joins = 0;
    auto engine = cpu::fexcore();
    cpu::enable_native_instruction_guard(*engine);
    runtime::ServiceProfile profile(*engine);
    auto* unary = profile.resident_unary(false);
    check(bool(unary) == (mode != plain && mode != timing), "timing or disabled");
    check(!profile.resident_unary(true), "traced");
    Clock::duration measured{};
    check(!runtime::ServiceProfile(*engine, &measured).resident_unary(false), "profiled");
    runtime::DirectServiceCalls reads(*engine,code,code+8192);
    engine->map(code,8192,5);
    engine->map(data,16384,6);
    engine->protect_data(data,16384,6);
    engine->write(code,image);
    engine->write(load,setup);
    engine->write(store,save);
    engine->write(stub,std::array<uint8_t,2>{0xcc,0xc3});
    engine->write(slot,std::bit_cast<std::array<uint8_t,8>>(stub));
    engine->write(data+256,std::bit_cast<std::array<uint8_t,32>>(std::array{add,stub,target,store}));
    std::array<uint8_t,64> lanes{};
    for (unsigned i=0; i<lanes.size(); ++i) lanes[i] = uint8_t(1 + 7*i);
    std::memcpy(lanes.data(), &arg, sizeof(arg));
    engine->write(data,lanes);
    constexpr uint32_t mxcsr = 0x1fa1;
    engine->write(data+128,std::bit_cast<std::array<uint8_t,4>>(mxcsr));
    if (mode == worker) engine->create({.rip=stub});
    const auto id = engine->create({.rip=load,.rsp=data+256,.rax=0xfffffffd,.rdi=data,.rdx=3});
    check(engine->run(id,64,limit,add).reason == cpu::Reason::stopped,"prologue");
    if (mode == pending || mode == fenced) {
        const cpu::GpuWriteRange range{mode == fenced ? slot : data+8192,8};
        check(engine->defer_gpu_writes({&range,1},[&] {
            ++joins;
            if (mode == fenced) engine->write(slot,std::bit_cast<std::array<uint8_t,8>>(stub+1));
        }), "defer");
    }
    const auto trap = engine->run(id,64,limit);
    check(trap.reason == cpu::Reason::service && trap.trap_pc == stub && !trap.state.rax &&
          runtime::service_guard::stack_word(reads,trap.state.rsp) == target, "call");
    const bool matches = runtime::service_guard::slot_and_stub(reads,slot,stub);
    if (mode == fenced) {
        check(!matches && joins == 1 && engine->scalar_args(id)[0] == arg, "stale slot");
        return;
    }
    check(matches, "invalid slot or stub");
    if (mode == spill) engine->jump_state(id);
    const auto op = sine ? services::guest_sinf : services::guest_cosf;
    if (unary) {
        check(!unary->try_unary32(id+1,0,op) && !unary->try_unary32(id,1,op), "owner or RAX");
        if (mode == error) {
            try {
                unary->try_unary32(id,0,op);
                check(false, "missing error");
            } catch (const std::runtime_error& e) {
                check(e.what() == std::string_view(sine ? "unsupported_sinf_argument" :
                                                         "unsupported_cosf_argument"), "error");
            }
            check(std::bit_cast<uint32_t>(engine->scalar_args(id)[0]) == std::bit_cast<uint32_t>(arg),
                  "failed operation changed input");
            return;
        }
    }
    const bool hit = unary && unary->try_unary32(id,0,op);
    check(hit == (mode == enabled || mode == pending || mode == cancel || mode == budget), "resident activation");
    if (!hit) {
        profile.set_scalar_result(id,op(profile.scalar_args(id)[0]));
        profile.set_rax(id,trap.state.rax);
    }
    const auto expected = op(arg);
    std::memcpy(lanes.data(), &expected, sizeof(expected));
    if (mode == budget) {
        check(!engine->try_checked_service_ret(id,0,limit,target,trap), "budget ignored");
        check(!unary->try_unary32(id,0,op), "reuse after failed RET");
        check(engine->scalar_args(id)[0] == expected, "result lost on retry");
    }
    if (mode == cancel) engine->cancel();
    const auto fast = engine->try_checked_service_ret(id,64,limit,target,trap);
    if (mode == cancel) {
        check(!fast && engine->run(id,64,limit).reason == cpu::Reason::cancelled, "cancelled RET");
        return;
    }
    check(bool(fast) == (mode != worker), "checked return");
    const auto stopped = fast ? *fast : engine->run(id,64,limit,target);
    check(stopped.reason == cpu::Reason::stopped && stopped.state.rip == target &&
          stopped.state.rsp == data+280 && !stopped.state.rax, "return state");
    if (unary) check(!unary->try_unary32(id,0,op), "post-return mutation");
    const auto out = engine->run(id,64,limit);
    check(out.reason == cpu::Reason::service && out.trap_pc == store+sizeof(save)-1 &&
          out.state.rax == 0x55 && out.state.rsp == data+288 && !joins, "flags or publication");
    std::array<uint8_t,64> result{};
    std::array<uint8_t,4> control{};
    engine->read(data+64,result);
    engine->read(data+132,control);
    check(result == lanes && std::bit_cast<uint32_t>(control) == mxcsr,"YMM or MXCSR");
    engine->finish_gpu_writes();
    check(joins == unsigned(mode == pending),"GPU order");
}
}

int main() try {
    using enum Mode;
    {
        auto engine = cpu::fexcore();
        unsetenv(option);
        check(!runtime::ServiceProfile(*engine).resident_unary(false), "unset");
        setenv(option,"yes",1);
        check(!runtime::ServiceProfile(*engine).resident_unary(false), "invalid opt-in");
        setenv(option,"1",1);
        setenv("PS5_SERVICE_PROFILE","1",1);
        check(!runtime::ServiceProfile(*engine).resident_unary(false), "legacy profiling");
        setenv("PS5_SERVICE_PROFILE","0",1);
        check(!runtime::ServiceProfile(*cpu::unicorn()).resident_unary(false), "reference engine");
    }
    for (auto mode : {plain, enabled, pending, spill, worker, cancel, timing, eager, budget, fenced})
        trial(mode,1.25f,true);
    for (float value : {-0.f, std::numeric_limits<float>::denorm_min(), std::numeric_limits<float>::max()})
        for (bool sine : {false,true}) trial(enabled,value,sine);
    trial(error,std::numeric_limits<float>::infinity(),true);
    trial(error,std::numeric_limits<float>::quiet_NaN(),false);
} catch (const std::exception& e) {
    std::fprintf(stderr,"native_service_unary %s\n",e.what());
    return 1;
}
