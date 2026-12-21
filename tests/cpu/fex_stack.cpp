#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <stdexcept>
#include <tuple>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x120000, stack = 0x100004000, size = 16384, sp = stack + size;
using Word = std::array<uint8_t, 8>;

void check(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

auto state(const Exit& result) {
    const auto& r = result.state;
    return std::tie(result.reason, result.detail, result.fault_address, result.trap_pc,
                    r.rip, r.rsp, r.rax, r.r8, r.r9, r.rdi, r.rcx, r.rdx, r.rsi, r.rbp, r.r11, r.fs);
}
}

int main() {
    auto reference = unicorn(), trial = fexcore();
    constexpr uint8_t program[]{
        0x54,                    // push rsp (original RSP)
        0x41,0x58,               // pop r8
        0xe8,3,0,0,0,            // call +11
        0xcc,0x90,0x90,
        0x41,0x50,               // push r8
        0x41,0x59,               // pop r9
        0xc3,
        0x5c,0xcc,               // +16: pop rsp (loaded value wins)
        0xe8,0,0,0,0,0x58,0xcc,  // +18: call next; pop rax
        0xe8,1,0,0,0,0xcc,       // +25: call +31
        0xc2,0x10,0,             // ret 16
        0x0f,0xc8,0xcc,          // +34: bswap eax (unsupported)
        0xe8,0xd6,0x1f,0,0,      // +37: call unmapped code +8192
        0xe8,1,0,0,0,0xcc,       // +42: call +48
        0xe8,0xd6,0xff,0xff,0xff,// +48: nested backward call +11
        0xc3,
    };
    for (auto* cpu : {reference.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(stack, size, 6);
        cpu->write(code, program);
    }
    auto run = [&](unsigned offset, uint64_t rsp, Reason reason, unsigned budget = 128,
                   uint64_t stop = 0, bool service = false) {
        auto execute = [&](Engine& cpu) {
            auto id = cpu.create({.rip=code + offset, .rsp=rsp, .rax=0x12345678});
            if (service) cpu.set_service_stop(id, stop);
            return cpu.run(id, budget, std::chrono::steady_clock::now() + 3s, service ? 0 : stop);
        };
        auto a = execute(*reference), b = execute(*trial);
        check(a.reason == reason && state(a) == state(b), "stack exit mismatch");
        std::array<uint8_t, size> left{}, right{};
        reference->read(stack, left);
        trial->read(stack, right);
        check(left == right, "stack contents mismatch");
        return b;
    };
    // Six native operations, then one charged INT3 service.
    trial->profile_frame(0);
    auto result = run(0, sp, Reason::service);
    trial->profile_frame(1);
    check(result.state.r8 == sp && result.state.r9 == sp && result.state.rsp == sp,
          "register stack round trip");
    for (unsigned n = 1; n <= 6; ++n) run(0, sp, Reason::budget, n);
    for (unsigned offset : {1, 3, 11, 13, 15, 8}) {
        run(0, sp, Reason::stopped, 128, code + offset);
        run(0, sp, Reason::stopped, 128, code + offset, true);
    }
    check(run(18, sp, Reason::service).state.rax == code + 23, "CALL next");
    check(run(25, sp - 16, Reason::service).state.rsp == sp, "RET imm16");
    check(run(42, sp, Reason::service).state.rsp == sp, "nested CALL");
    for (auto* cpu : {reference.get(), trial.get()}) cpu->write(sp - 8, std::bit_cast<Word>(stack + 64));
    check(run(16, sp - 8, Reason::service).state.rsp == stack + 64, "POP RSP order");
    run(0, sp - 1, Reason::service); // unaligned reference path
    for (auto* cpu : {reference.get(), trial.get()}) cpu->protect_data(stack, size, 4);
    for (unsigned offset : {0, 3, 11}) {
        auto denied = run(offset, sp, Reason::fault);
        check(denied.detail == "write_protected" && denied.state.rsp == sp &&
              denied.state.rip == code + offset && denied.fault_address == sp - 8,
              "protected stack modified before fault");
    }
    for (auto* cpu : {reference.get(), trial.get()}) cpu->protect_data(stack, size, 6);
    for (unsigned offset : {1, 15, 16, 31}) {
        auto denied = run(offset, sp, Reason::fault);
        check(denied.detail == "read_unmapped" && denied.state.rsp == sp &&
              denied.state.rip == code + offset && denied.fault_address == sp,
              "unmapped stack modified before fault");
    }

    // Populate a valid return hint, then overwrite just the guest stack.
    // The effective RET target must come from the live word, even on a hit
    // in the same slot. Fetch faults happen after the reference pop.
    for (uint64_t target : {code + 34, code + 8192, stack, uint64_t{0}}) {
        run(3, sp, Reason::stopped, 128, code + 15);
        for (auto* cpu : {reference.get(), trial.get()}) cpu->write(sp - 8, std::bit_cast<Word>(target));
        auto ret = run(15, sp - 8, target == code + 34 ? Reason::service : Reason::fault);
        if (target == code + 34) check(ret.state.rax == 0x78563412, "overwritten RET");
        else check(ret.fault_address == target && ret.state.rsp == sp &&
                   ret.state.rip == target, "RET fault target");
    }
    auto bad_call = run(37, sp, Reason::fault);
    Word saved{};
    trial->read(sp - 8, saved);
    check(bad_call.fault_address == code + 8192 && bad_call.state.rsp == sp - 8 &&
          std::bit_cast<uint64_t>(saved) == code + 42, "unmapped CALL target");

    // Invalidate both generated code and the saved return target.
    run(3, sp, Reason::stopped, 128, code + 15);
    for (auto* cpu : {reference.get(), trial.get()})
        cpu->write(code + 8, std::array<uint8_t, 3>{0x0f, 0xc8, 0xcc});
    check(run(15, sp - 8, Reason::service).state.rax == 0x78563412, "stale return linkage");
}
