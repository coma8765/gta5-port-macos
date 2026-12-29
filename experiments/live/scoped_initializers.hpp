#pragma once

#include "profile.hpp"
#include "runtime/generated_startup.hpp"

#include <bit>
#include <cstring>

namespace ps5::runtime::live_profile {
// Run loader-owned PRX initializers on the scheduled main thread. The entry
// record stays above the nested calls, which use the usual scoped services.
class ScopedInitializers {
    const PreparedStartup& startup;
    size_t returned{};

public:
    static constexpr uint64_t stub = callbacks + 0x280;
    static constexpr uint64_t stop = stub + 8;
    explicit ScopedInitializers(const PreparedStartup& startup) : startup(startup) {}

    cpu::Registers install(cpu::Engine& engine) const {
        auto entry = startup.entry;
        if (startup.constructors.empty()) return entry;
        // A checked return supplies the next target in RAX, or zero to
        // restore the original argument record and jump to the main CRT.
        auto code = std::to_array<uint8_t>({
            0x31,0xff, 0x31,0xf6, 0x31,0xd2,   // no module arguments
            0xff,0xd0, 0xcc,                    // call rax, checked return
            0x48,0x85,0xc0, 0x75,0xf2,         // test rax,rax / jne stub
            0x48,0x83,0xc4,0x08,               // add rsp,8
            0x48,0xbf, 0,0,0,0,0,0,0,0,       // mov rdi,argument record
            0x48,0xbe, 0,0,0,0,0,0,0,0,       // mov rsi,exit hook
            0x48,0xb8, 0,0,0,0,0,0,0,0,       // mov rax,entry
            0xff,0xe0                           // jmp rax
        });
        static_assert(stub + code.size() <= callbacks + page);
        std::memcpy(code.data() + 20, &entry.rdi, 8);
        std::memcpy(code.data() + 30, &entry.rsi, 8);
        std::memcpy(code.data() + 40, &entry.rip, 8);
        engine.write(stub, code);
        entry.rsp -= 8; // align before CALL
        entry.rip = stub;
        entry.rax = startup.constructors.front().address;
        return entry;
    }

    bool pending() const { return returned < startup.constructors.size(); }

    void advance(cpu::Engine& engine, unsigned main, const cpu::Registers& regs) {
        std::array<uint8_t, 8> saved{}, self{};
        if (!pending() || regs.rsp != startup.entry.rsp - 8 || regs.fs != startup.entry.fs ||
            engine.memory().read(regs.fs, self) != cpu::CopyResult::ok ||
            std::bit_cast<uint64_t>(self) != regs.fs ||
            engine.memory().read(startup.entry.rsp, saved) != cpu::CopyResult::ok ||
            std::bit_cast<uint64_t>(saved) != callbacks)
            throw std::runtime_error("invalid_dependency_return");
        ++returned;
        engine.set_rax(main, pending() ? startup.constructors[returned].address : 0);
    }

    template<class Archive> void checkpoint(Archive& ar) {
        if (startup.constructors.empty()) return;
        ar(returned);
        if (returned > startup.constructors.size()) throw std::runtime_error("invalid_dependency_state");
    }
};
}
