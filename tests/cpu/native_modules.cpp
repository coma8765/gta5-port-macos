// Include the adapter to exercise its exact host-owned binding table.
#include "cpu/arm_native.cpp"
#include "cpu/native_threads.hpp"
#include "warm_invalid.hpp"

using namespace ps5::cpu;
using namespace ps5::cpu::arm_native;

namespace {
constexpr uint64_t base = 0x200000, data = 0x300000;
static_assert(fixed_read_pages.size() == 1 && fixed_read_pages[0] == data);
#define check(ok) do { if (!(ok)) throw std::runtime_error(#ok); } while (false)

void failures(FexMemory& memory) {
    auto reject = [&](auto change, std::string_view expected) {
        auto binding = bindings[0];
        change(binding);
        auto result = module::resolve(memory, {&binding, 1});
        check(!result.program && result.reason && result.reason == expected);
    };
    reject([](auto& b) { b.name = "warm_nonexistent.bin"; }, "missing");
    reject([](auto& b) { ++b.size; }, "size");
    reject([](auto& b) { b.digest[0] ^= 1; }, "digest");
    reject([](auto& b) { ++b.descriptor.abi; }, "incompatible");
    reject([](auto& b) { ++b.descriptor.generator; }, "incompatible");
    reject([](auto& b) { b.descriptor.required_cpu |= 1ULL << 63; }, "incompatible");
    reject([](auto& b) { b.descriptor.services = Services(2); }, "incompatible");
    reject([](auto& b) { b.descriptor.image.base += 4096; }, "image");
    reject([](auto& b) { b.name = "warm_invalid.bin"; b.digest = invalid; }, "metadata");
    module::Binding duplicates[]{bindings[0], bindings[0]};
    auto result = module::resolve(memory, duplicates);
    check(!result.program && std::string_view(result.reason) == "ambiguous");
}

void lifetime(FexMemory& memory) {
    auto result = module::resolve(memory, bindings);
    std::weak_ptr<const Program> lease = result.program;
    {
        Dispatcher dispatcher(std::move(result.program));
        check(dispatcher.admit(memory));
        {
            Worker worker;
            auto job = [&] {
                uint64_t regs[16]{};
                uint8_t low[256]{}, high[256]{}, cancel{};
                Bank bank{regs, low, high, base, 3, 0, 2, 0x1f80, true};
                check(dispatcher.run(bank, memory, base+11, 0, cancel, false, false, nullptr,
                      [](void*, Bank&) { return false; }) == arm_native::Exit::stop);
                check(regs[0] == 21 && !lease.expired());
                // GPU writeback uses this synchronous handoff to the owner.
                worker.on_owner([&] { check(!lease.expired() && dispatcher.current(memory)); });
            };
            worker.invoke(job);
        }
        check(!lease.expired());
    }
    check(lease.expired());
}

void run(unsigned value) {
    FexMemory memory;
    auto text = memory.map(base, 8192, 5);
    uint8_t code[]{0x8b,5,0xfa,0xff,0x0f,0,0x83,0xc0,uint8_t(value),0xeb,0,0xff,0xe2};
    std::memcpy(text, code, sizeof(code));
    text[4095] = 0xb8;
    text[4096] = 41;
    auto page = memory.map(data, 4096, 6);
    page[0] = 20;
    memory.bump_text_epoch();
    if (value == 1) {
        unsetenv("PS5_EXPERIMENT_ARM_COLD");
        Dispatcher disabled;
        check(!disabled.admit(memory) && !disabled.lookup(base));
        setenv("PS5_EXPERIMENT_ARM_COLD", "1", 1);
        Dispatcher none(std::shared_ptr<const Program>{});
        check(!none.admit(memory) && !none.lookup(base));
        failures(memory);
        lifetime(memory);
    }
    Dispatcher d;
    d.direct_memory = true;
    check(!d.lookup(base) && d.admit(memory) && d.warm_sites().size() == 1 &&
          d.warm_sites().front() == base+11 && !d.lookup(base+4095));
    auto block = d.lookup(base);
    uint64_t regs[16]{};
    uint8_t low[256]{}, high[256]{}, cancel{};
    uint32_t mxcsr = 0x1f80, flags = 2;
    uint16_t modified{};
    auto invoke = [&] {
        uint64_t pc = base;
        return d.execute(block, memory, regs, low, high, mxcsr, modified, flags, pc, 3,
                         0, 0, cancel, false, true);
    };
    check(invoke() == 3 && regs[0] == 20 + value);
    memory.protect(data, 4096, FexMemory::gpu_only);
    check(d.admit(memory) && invoke() == 0);
    memory.protect(data, 4096, 6);
    page[0] = 71;
    check(d.admit(memory) && invoke() == 3 && regs[0] == 71 + value);
    Bank bank{regs, low, high, base+4095, 1, 0, flags, mxcsr, true};
    check(d.run(bank, memory, base+4100, 0, cancel, false, false, nullptr,
                [](void*, Bank&) { return false; }) == arm_native::Exit::stop && regs[0] == 41);
    // A changed byte in an uncompiled gap invalidates the selected module.
    text[1024] = 1;
    memory.bump_text_epoch();
    check(!d.admit(memory) && !d.lookup(base) && !invoke());
    Dispatcher unknown;
    check(!unknown.admit(memory) && !unknown.lookup(base));
    text[1024] = 0;
    text[8] = 3 - value;
    memory.bump_text_epoch();
    check(!d.admit(memory) && !invoke()); // Never switch programs inside a session.
}
}

int main() {
    check(Dispatcher::linked_programs().empty());
    run(1);
    run(2);
}
