// Exercise the real generated entry tables without a JIT or guest assets.
#include "cpu/arm_native.hpp"
#include <stdexcept>

using namespace ps5::cpu;

namespace {
constexpr uint64_t shared = 0x100fff, other = 0x200000;

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

struct Session {
    FexMemory memory;
    arm_native::Dispatcher dispatcher;
    uint8_t* code;
    uint8_t* extra = memory.map(other, 4096, 5);
    uint8_t* tail = memory.map(other + 4096, 4096, 5); // A separate allocation.

    explicit Session(unsigned permissions = 5)
        : code(memory.map(shared - 4095, 8192, permissions) + 4095) {}

    void load(uint8_t value, bool third = false) {
        code[0] = 0xb8;
        code[1] = value;
        extra[0] = third ? 0xb8 : 0;
        extra[1] = 33;
        extra[4094] = 0x90;
        extra[4095] = 0xc5;
        tail[0] = 0xfa;
        tail[1] = 0x2c;
        tail[2] = 0xc1;
        tail[3] = 0xff;
        tail[4] = 0xc8;
        memory.bump_text_epoch();
    }

    void run(arm_native::Block block, uint64_t pc, uint64_t expected) {
        const auto start = pc;
        uint64_t regs[16]{};
        uint8_t low[256]{}, high[256]{}, cancel{};
        uint32_t flags = 2, mxcsr = 0x1f80;
        uint16_t dirty{};
        const auto count = dispatcher.execute(block, memory, regs, low, high, mxcsr, dirty,
                                              flags, pc, 8, 0, 0, cancel);
        check(count == (expected ? 1 : 0) && pc == start + 5 * count && regs[0] == expected,
              "unexpected native execution");
    }

    arm_native::Block select(uint64_t pc, uint64_t expected, bool warm) {
        check(dispatcher.validate_generation(memory), "unique program rejected");
        const auto hints = dispatcher.warm_sites();
        check(warm ? hints.size() == 1 && hints.front() == pc : hints.empty(), "wrong warm hints");
        const auto block = dispatcher.lookup(pc);
        check(block && !dispatcher.lookup(pc + 5), "missing entry or unexpected continuation");
        check(!dispatcher.lookup(pc == shared ? other : shared), "foreign entry exposed");
        run(block, pc, expected);
        return block;
    }

    void fallback() {
        check(!dispatcher.validate_generation(memory), "non-unique selection accepted");
        check(!dispatcher.lookup(shared) && !dispatcher.lookup(other), "fallback retained entry");
        check(dispatcher.warm_sites().empty(), "fallback retained warm hints");
    }

    void page_bridge() {
        using namespace arm_native;
        constexpr auto gap = other + 4095, end = gap + 6;
        check(!dispatcher.lookup(gap) && dispatcher.admit(memory), "bridge admission");
        uint64_t regs[16]{77};
        uint32_t low[64]{}, high[64]{};
        low[4] = 0x3fe00000; // 1.75f in XMM1.
        high[4] = 123;
        uint8_t cancel{};
        uint16_t dirty{};
        uint64_t pc = gap - 1;
        uint32_t flags = 3, mxcsr = 0x1f80;
        check(dispatcher.execute(dispatcher.lookup(pc), memory, regs, low, high, mxcsr,
                                 dirty, flags, pc, 3, end, 0, cancel) == 1 && pc == gap,
              "ordinary dispatch used a bridge");
        unsigned calls{};
        Bank bank{regs, low, high, gap - 1, 3, 999, flags, mxcsr, true, 2};
        auto execute = [&] {
            return dispatcher.run(bank, memory, end, 0, cancel, false, false, &calls,
                                  [](void* opaque, Bank&) {
                                      ++*static_cast<unsigned*>(opaque);
                                      return false;
                                  });
        };
        const auto entries = dispatcher.entries;
        check(execute() == arm_native::Exit::stop && bank.pc == end && !bank.left && !calls &&
              dispatcher.entries == entries + 1 && regs[0] == 0 && bank.flags == 0x47 &&
              bank.dirty == 2 && bank.mxcsr == mxcsr && bank.tls == 999 &&
              low[4] == 0x3fe00000 && high[4] == 123, "bridged state or accounting");
        regs[0] = 77;
        bank.pc = gap;
        bank.left = 1;
        bank.fp_enabled = false;
        check(execute() == arm_native::Exit::unsupported && bank.pc == gap && bank.left == 1 &&
              calls == 1 && regs[0] == 77 && bank.dirty == 2, "declined bridge made progress");
        bank.fp_enabled = true;
        check(execute() == arm_native::Exit::yield && bank.pc == gap + 4 && !bank.left &&
              calls == 1 && regs[0] == 1, "bridge exceeded budget");
        for (auto* byte : {extra + 4095, tail + 2}) {
            *byte ^= 1;
            memory.bump_text_epoch();
            check(execute() == arm_native::Exit::invalidated && dispatcher.validate_generation(memory) &&
                  !dispatcher.admit(memory) && execute() == arm_native::Exit::invalidated,
                  "stale bridge on changed text");
            *byte ^= 1;
            memory.bump_text_epoch();
            check(dispatcher.admit(memory), "restored bridge rejected");
        }
    }
};
}

int main() {
    Session writable(7);
    writable.load(11);
    writable.fallback(); // Matching bytes in writable memory cannot qualify.
    Session first;
    first.load(44);
    first.fallback();
    first.load(11);
    auto a = first.select(shared, 11, true);
    {
        Session second;
        second.load(22);
        auto b = second.select(shared, 22, false);
        first.run(a, shared, 11);
        second.run(a, shared, 0);
        first.load(22);
        first.run(a, shared, 0); // Stale pointer presented before the next lookup.
        first.select(shared, 22, false);
        second.run(b, shared, 22);
    }
    first.load(11, true);
    first.fallback(); // A and C both match. Order must not break the tie.
    first.run(a, shared, 0);
    first.load(44, true);
    first.select(other, 33, true);
    first.page_bridge();
    first.load(11);
    first.select(shared, 11, true);
    Session fresh;
    fresh.load(22);
    fresh.select(shared, 22, false);
}
