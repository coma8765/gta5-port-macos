// A generated integer fixture enters an arbitrary service through RET.
// Compare its continuation with a complete reference Unicorn execution.
#include "ps5/cpu.hpp"
#ifdef PS5_ARM_SERVICE_RESUME
#include "native_service_compiled.hpp"
#endif
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <vector>

using namespace ps5::cpu;
namespace {
using Clock = std::chrono::steady_clock;
constexpr auto forever = Clock::time_point::max();
constexpr uint64_t code = 0x1700000, add = code+36, alternate = code+39;
constexpr uint64_t stub = code+128, flags = code+192, end = code+256;
constexpr uint64_t data = code+16384, sp = data+512;
enum Case {
    plain, changed_argument, changed_slot, changed_text, flags_set, flags_clear, stop, budget,
    expired, cancel, refused, repeated, spill_before, spill_after, switch_owner, worker, pending,
    new_owner, reset, post_writes, fresh_target, service_stop, stack_fence,
    ret_budget, ret_deadline, count
};

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

struct Record {
    std::vector<Exit> exits;
    double value{};
    uint32_t mxcsr{};
};
Record trial(Engine& cpu, bool native, Case test, const std::array<uint8_t,43>& image) {
    Record record;
    bool joined = false;
    if (native) enable_native_instruction_guard(cpu);
    cpu.map(code,8192,5);
    cpu.map(data,16384,6);
    cpu.protect_data(data,16384,6);
    cpu.write(code,image);
    cpu.write(stub,std::array<uint8_t,2>{0xcc,0xc3});
    // LAHF, MOVZX ECX, AH, INT3. The fallback observes arithmetic flags
    // from the ADD before the service, independent of the updated RAX.
    cpu.write(flags,std::array<uint8_t,5>{0x9f,0x0f,0xb6,0xcc,0xcc});
    cpu.write(end,std::array<uint8_t,1>{0xcc});
    auto word = [&](uint64_t at, uint64_t target) {
        cpu.write(at, std::bit_cast<std::array<uint8_t,8>>(target));
    };
    auto target = test == flags_set || test == flags_clear ? flags : add;
    word(sp,stub);
    word(sp+8,target);
    word(sp+16,end);
    const Registers initial{.rip=add,.rsp=sp,.rax=test == flags_set ? 0xffffffffULL : 5ULL,
                            .r11=37,.rdx=1,.r8=123,.r9=42};
    const auto primary = cpu.create(initial);
    auto id = primary;
    unsigned child{};
    if (test == worker || test == switch_owner) {
        child = cpu.create(test == worker ? initial : Registers{.rip=end,.rsp=sp+512});
        if (test == worker) id = child;
    }
    if (test == pending && native) {
        const GpuWriteRange range{data+8192,8};
        check(cpu.defer_gpu_writes({&range,1}, [&]{ joined = true; }), "GPU registration");
    }
    auto run = [&](unsigned thread, uint64_t steps=64, uint64_t until=0, Clock::time_point deadline=forever) {
        auto exit = cpu.run(thread,steps,deadline,until);
        record.exits.push_back(exit);
        return exit;
    };
    const auto trap = run(id,64,0,forever);
    check(trap.reason == Reason::service && trap.trap_pc == stub && trap.state.rsp == sp+8,
          "service admission");
    if (test == spill_before) (void)cpu.jump_state(id);
    if (test == changed_slot || test == fresh_target) {
        word(sp+8,alternate);
        target = alternate;
    }
    cpu.set_rax(id,test == changed_argument ? 0xffffffff : 0x1234);
    cpu.set_r11(id,0x123456789abcdef0ULL);
    cpu.set_double_result(id,123.125);
    if (native) {
        if (test == stack_fence) {
            const GpuWriteRange range{sp+8,8};
            check(cpu.defer_gpu_writes({&range,1}, [&]{ joined = true; }), "stack publication");
            check(!cpu.try_checked_service_ret(id,64,forever,target,trap) && !joined,"fenced RET");
            cpu.finish_gpu_writes();
            check(joined,"stack fence release");
            joined = false;
        }
        if (test == ret_budget || test == ret_deadline)
            check(!cpu.try_checked_service_ret(id,test == ret_budget ? 0 : 64,
                  test == ret_budget ? forever : Clock::time_point{},target,trap),"refused RET");
        if (test == refused || test == changed_slot)
            check(!cpu.try_checked_service_ret(id,64,forever,test == changed_slot ? add : add+1,trap),
                  "accepted stale target");
        auto result = cpu.try_checked_service_ret(id,64,forever,target,trap);
        if (test == worker) check(!result,"worker shortcut");
        else check(result && result->reason == Reason::stopped,"checked return");
        if (result) record.exits.push_back(*result);
        else run(id,64,target,forever);
        if (test == repeated)
            check(!cpu.try_checked_service_ret(id,64,forever,target,trap),"repeated return");
    } else run(id,64,target,forever);

    if (test == new_owner) cpu.create({.rip=end,.rsp=sp+512});
    if (test == reset) {
        cpu.reset_thread(id,{.rip=alternate,.rsp=sp+16,.rax=67,.rdx=8});
        cpu.set_double_result(id,123.125);
    }
    if (test == post_writes) {
        cpu.set_rax(id,0xffffff0f);
        cpu.set_r11(id,0x1223344556677889ULL);
        cpu.set_scalar_result(id,-0.0f);
        cpu.set_double_result(id,123.125);
    }
    if (test == service_stop) {
        cpu.set_service_stop(id,target);
        check(run(id,64,0,forever).reason == Reason::stopped,"immediate service stop");
        cpu.set_service_stop(id,0);
    }
    if (test == changed_text) cpu.write(add,std::array<uint8_t,2>{0x29,0xd0}); // SUB
    if (test == spill_after) (void)cpu.jump_state(id);
    if (test == switch_owner)
        check(run(child,64,0,forever).trap_pc == end,"context switch");
    if (test == stop)
        check(run(id,64,target,forever).reason == Reason::stopped,"immediate stop");
    if (test == budget)
        check(run(id,0,0,forever).reason == Reason::budget,"zero budget");
    if (test == expired)
        check(run(id,64,0,Clock::time_point{}).reason == Reason::cancelled,"expired deadline");
    if (test == cancel) {
        cpu.cancel();
        check(run(id,64,0,forever).reason == Reason::cancelled,"cancellation");
    } else {
        const auto last = run(id,64,0,forever);
        check(last.reason == Reason::service,"continuation");
        if (test == changed_text)
            check(last.state.rax == 0x1233, "modified SUB was not executed");
        if (test == flags_set || test == flags_clear)
            check(last.state.rcx == (test == flags_set ? 0x57u : 6u),"live flags");
    }
    check(!joined,"early publication");
    cpu.finish_gpu_writes();
    check(joined == (native && test == pending),"missing publication");
    record.value = cpu.double_arg(id);
    record.mxcsr = cpu.jump_state(id).mxcsr;
    return record;
}

auto state(const Exit& e) {
    return std::tuple{e.reason, e.trap_pc, e.detail, e.fault_address,
                      std::bit_cast<std::array<uint64_t,12>>(e.state)};
}
}

int main(int argc, char** argv) try {
    if (argc == 2 && std::string_view(argv[1]) == "--compiled") {
#ifdef PS5_ARM_SERVICE_RESUME
        using Test = compiled_service::Case;
        for (auto test : {Test::normal, Test::missing, Test::redirected, Test::after_cancel,
                          Test::before_cancel, Test::short_budget, Test::exhausted, Test::disabled,
                          Test::finite_deadline, Test::stop_at_ret, Test::resume_disabled,
                          Test::checked_prefix, Test::unprepared})
            compiled_service::compare(test);
        return 0;
#else
        return 77;
#endif
    }
#ifdef PS5_ARM_SERVICE_RESUME
    if ((argc == 3 || argc == 4) && std::string_view(argv[1]) == "--bench") {
        const std::string_view mode = argv[2];
        check(mode == "checked" || mode == "compiled", "expected checked or compiled");
        check(argc == 3 || std::string_view(argv[3]) == "miss", "expected miss");
        compiled_service::bench(mode == "compiled", argc == 4);
        return 0;
    }
#endif
    std::array<uint8_t,43> image;
    check(std::fread(image.data(),1,image.size(),stdin) == image.size(),"fixture input");
    for (int k = 0; k < count; ++k) {
        std::fprintf(stderr,"resume case=%d\n", k);
        const auto a = trial(*unicorn(), false, Case(k), image);
        const auto b = trial(*fexcore(), true, Case(k), image);
        check(a.exits.size() == b.exits.size(),"exit count");
        for (size_t i = 0; i < a.exits.size(); ++i)
            check(state(a.exits[i]) == state(b.exits[i]),"exit state mismatch");
        check(a.value == 123.125 && b.value == a.value && a.mxcsr == b.mxcsr,"vector state");
    }
    std::puts("checked service resume passed");
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"service resume failure %s\n",e.what());
    return 1;
}
