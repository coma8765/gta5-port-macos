// A generated integer fixture enters an arbitrary service through RET.
// Compare its continuation with a complete reference Unicorn execution.
#include "ps5/cpu.hpp"
#ifdef PS5_ARM_SERVICE_RESUME
#include "native_service_compiled.hpp"
#include "cpu/native_threads.hpp"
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

#ifdef PS5_ARM_SERVICE_RESUME
namespace ps5::cpu {
bool resident_thread_for_test(const Engine&, unsigned);
}

namespace ps5::cpu::compiled_service {
enum class Return { normal, refill, changed, invalid, unmapped, opcode, pending, limited, stopped, cancelled, worker, resident };

// The import lives outside the generated program. The same scheduler quantum
// must cover its C3, the generated caller and the next service boundary.
enum class Hint { none, comparison, stale, split_return, changed_epoch };
auto scoped(Engine& cpu, Return test, bool offer, unsigned rounds = 1, Hint hint = Hint::none) {
    auto* native = native_service_text(cpu);
    if (native && test == Return::resident) enable_native_instruction_guard(cpu);
    constexpr uint64_t service = 0x70000000, alias = sp - 4096 + (1 << 20);
    const auto entry = rounds > 1 ? code + 0x60 : code;
    const auto caller = entry + 5;
    cpu.map(code - 4096, 12288, 5);
    cpu.map(service, 4096, 5);
    if (test == Return::refill) cpu.map(alias, 4096, 6);
    cpu.map(data, 16384, 6);
    cpu.write(code, service_image);
    cpu.write(code - 4096, service_seed);
    cpu.write(done, std::array<uint8_t, 1>{0xcc});
    cpu.write(done + 1, service_dump);
    std::array<uint8_t, 4096> stubs;
    stubs.fill(0xcc);
    stubs[1] = 0xc3;
    cpu.write(service, stubs);
    cpu.write(slot, std::bit_cast<Word>(service));
    std::array<uint8_t, 512> seed;
    for (unsigned i = 0; i < seed.size(); ++i) seed[i] = uint8_t(3 + 37 * i);
    cpu.write(data, seed);
    if (test == Return::worker) cpu.create({.rip=done, .rsp=sp+512});
    const auto id = cpu.create({.rip=code-4096, .rsp=sp, .fs=tls, .rax=5, .rdi=data,
                                .rsi=data+1024, .rdx=1, .rcx=rounds > 1 ? rounds : 0, .r8=entry, .r9=47, .rbp=sp+128});
    // Rotate between two children before resuming the one-instruction return.
    const auto peer = hint == Hint::split_return ? cpu.create({.rip=done, .rsp=sp+512}) : 0;
    if (native) check(prepare_arm_session(cpu, Clock::now() + std::chrono::seconds(5)), "scoped admission");
    check(cpu.run(id, 64, forever, entry).reason == Reason::stopped, "scoped seed");
    const auto trap = cpu.run(id, 64, forever);
    check(trap.reason == Reason::service && trap.trap_pc == service && trap.state.rsp == sp-8,
          "missing scoped service");
    // Explicit image admission must leave unguarded reference execution alone.
    if (!offer && test != Return::resident)
        check(!resident_thread_for_test(cpu, id), "resident reference service");
    Word link{};
    check(cpu.memory().read(sp-8, link) == CopyResult::ok && std::bit_cast<uint64_t>(link) == caller,
          "scoped caller");
    cpu.set_rax(id, 0x1234);
    cpu.set_r11(id, 0x123456789abcdef0ULL);
    cpu.set_scalar_result(id, -0.0f);
    const auto target = test == Return::invalid ? data+16384 : caller;
    if (test == Return::invalid) cpu.write(sp-8, std::bit_cast<Word>(target));
    if (offer && (hint == Hint::comparison || hint == Hint::stale)) {
        auto paused = trap.state;
        if (hint == Hint::stale) ++paused.rsp;
        offer_comparison_resume(cpu, id, paused);
    } else if (offer) offer_scoped_return(cpu, id, trap, target);
    if (test == Return::changed) cpu.write(sp-8, std::bit_cast<Word>(code+0x40));
    // Replace the shared data TLB slot without touching the return word.
    if (test == Return::refill) cpu.read(alias, link);
    if (test == Return::unmapped) cpu.unmap_data(data+4096, 4096);
    if (test == Return::opcode) cpu.write(service+1, std::array<uint8_t, 2>{0x90, 0xc3});
    if (hint == Hint::changed_epoch) cpu.write(service+32, std::array<uint8_t, 1>{0x90});
    if (test == Return::cancelled) cpu.cancel();
    if (test == Return::worker) {
        const auto other = cpu.run(peer, 64, forever);
        check(other.reason == Reason::service && other.trap_pc == done && other.state.rsp == sp+512 &&
              !other.state.fs && !other.state.rax && !other.state.r11 && !std::bit_cast<uint32_t>(cpu.scalar_args(peer)[0]),
              "wrong thread consumed return");
    }
    if (native) cpu.profile_frame(1);
    const auto handoffs = [&] { return arm_native::thread_stats(cpu).handoffs; };
    const bool placement = native && offer && test == Return::worker;
    const auto before = placement ? handoffs() : 0;
#if defined(PS5_ARM_WORKER_SHADOW) || defined(PS5_ARM_SERVICE_PROBE)
    const auto expected = before + 1 + (hint == Hint::split_return);
#else
    const auto expected = before + (hint == Hint::stale || hint == Hint::changed_epoch);
#endif
    if (hint == Hint::split_return) {
        const auto ret = cpu.run(id, 1, forever);
        check(ret.reason == Reason::budget && ret.state.rip == caller && ret.state.rsp == sp,
              "worker return crossed its budget");
    }
    const auto first = cpu.run(id, test == Return::pending ? 0 : test == Return::limited ? 1 : 64,
                               forever, test == Return::stopped ? service+1 : 0);
    if (placement)
        check(handoffs() == expected, "wrong continuation host");
    auto last = first;
    // The generated loop decrements ECX and calls this same import again.
    for (unsigned i = 1; i < rounds; ++i) {
        check(last.reason == Reason::service && last.trap_pc == service && last.state.rsp == sp-8 &&
              last.state.fs == tls && last.state.rcx == rounds-i && last.state.rax == 0x1234 &&
              last.state.r11 == 0x123456789abcdef0ULL &&
              std::bit_cast<uint32_t>(cpu.scalar_args(id)[0]) == std::bit_cast<uint32_t>(-float(i-1)),
              "scoped loop lost service state");
        cpu.set_scalar_result(id, -float(i));
        offer_scoped_return(cpu, id, last, caller);
        last = cpu.run(id, 64, forever);
    }
    if (test == Return::unmapped || test == Return::invalid) {
        const bool stack = test == Return::unmapped;
        check(first.reason == Reason::fault && first.fault_address == (stack ? sp-8 : data+16384) &&
              first.state.rsp == (stack ? sp-8 : sp), "scoped fault ordering");
    } else if (test == Return::cancelled) {
        check(first.reason == Reason::cancelled && first.state.rip == service+1, "scoped cancellation");
    } else {
        if (test == Return::pending || test == Return::limited || test == Return::stopped) {
            check(first.reason == (test == Return::stopped ? Reason::stopped : Reason::budget) &&
                  first.state.rip == (test == Return::limited ? caller : service+1), "scoped RET budget");
            last = cpu.run(id, 64, forever);
        }
        check(last.reason == Reason::service && last.trap_pc == done && last.state.rsp == sp &&
              last.state.rax == 0x1234, "scoped continuation");
    }
    if (native) cpu.profile_frame(2);
    if (last.reason == Reason::service) {
        last = cpu.run(id, 64, forever);
        check(last.reason == Reason::service && last.trap_pc == done+sizeof(service_dump), "scoped flags and YMM");
    }
    if (placement)
        check(handoffs() == expected + 1, "continuation hint leaked");
    std::array<uint8_t, 2048> memory;
    cpu.read(data, memory);
    const auto s = cpu.jump_state(id);
    if (rounds > 1) cpu.profile_frame(3); // Include the final spill.
    return std::tuple{observe(trap), observe(first), observe(last), memory,
                      s.rbx, s.r12, s.r13, s.r14, s.r15, s.fpcw, s.mxcsr};
}

void continuation_placement() {
    configure();
    const auto reference = scoped(*fexcore(), Return::worker, false);
    for (auto hint : {Hint::comparison, Hint::stale, Hint::split_return, Hint::changed_epoch})
        check(reference == scoped(*native_arm64(), Return::worker, true, 1, hint),
              "worker continuation changed guest state");
}

void compare_scoped() {
    configure();
    setenv("PS5_FEX_TIMING", "1", 1);
    // Only the fixture can force eager transfers on the admitted owner.
    setenv("PS5_FEX_LAZY_STATE", "0", 1);
    const auto eager = scoped(*native_arm64(), Return::normal, true, 1024);
    setenv("PS5_FEX_LAZY_STATE", "1", 1);
    check(eager == scoped(*native_arm64(), Return::normal, true, 1024), "scoped bank changed guest state");
    for (auto test : {Return::normal, Return::refill, Return::changed, Return::invalid, Return::unmapped, Return::opcode,
                      Return::pending, Return::limited, Return::stopped, Return::cancelled, Return::worker, Return::resident}) {
        std::fprintf(stderr, "scoped case=%d\n", int(test));
        const auto reference = scoped(*fexcore(), test, false);
        check(reference == scoped(*native_arm64(), test, true), "scoped return changed guest state");
        if (test == Return::normal)
            check(reference == scoped(*unicorn(), test, false), "scoped reference changed guest state");
    }
}
}
#endif

int main(int argc, char** argv) try {
#ifdef PS5_ARM_SERVICE_RESUME
    if (argc == 2 && std::string_view(argv[1]) == "--scoped") {
        compiled_service::compare_scoped();
        return 0;
    }
#endif
    if (argc == 2 && std::string_view(argv[1]) == "--compiled") {
#ifdef PS5_ARM_SERVICE_RESUME
        using Test = compiled_service::Case;
        for (auto test : {Test::normal, Test::missing, Test::redirected, Test::after_cancel,
                          Test::before_cancel, Test::short_budget, Test::exhausted,
                          Test::finite_deadline, Test::stop_at_ret, Test::resume_disabled,
                          Test::checked_prefix, Test::unprepared})
            compiled_service::compare(test);
        for (auto test : {Test::normal, Test::missing, Test::redirected, Test::after_cancel,
                          Test::before_cancel, Test::short_budget, Test::exhausted, Test::bad_slot,
                          Test::bad_stub, Test::stack_fence, Test::slot_fence, Test::checked_prefix})
            compiled_service::compare(test, 0x3fa00000, true);
        for (auto bits : {0x80000000u, 0x7f800000u, 0x7fc01234u})
            compiled_service::compare(Test::normal, bits, true);
        compiled_service::continuation_placement();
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
