#pragma once
#include "runtime/agc_cycle_sync.hpp"
#include "runtime/agc_acquire.hpp"
#include "runtime/agc_patch.hpp"
#include "runtime/agc_relocate.hpp"

// Generated guest inputs for the normal flush following EVENT_WRITE(44).
// Execute each operation separately so the next callback sees the real DCB.
struct CycleFlushFixture {
    uint64_t relocated{};
    ps5::runtime::AcquireBuffer allocation;

    void invoke(ps5::cpu::Engine& engine, const ps5::runtime::PlatformCall& site, uint64_t base,
                uint64_t dcb, ps5::runtime::SurfaceSyncCursor& cursor, auto put, auto word) {
        invoke(engine, site, base, dcb, cursor, put, word, [](const auto&) {});
    }

    void invoke(ps5::cpu::Engine& engine, const ps5::runtime::PlatformCall& site, uint64_t base,
                uint64_t dcb, ps5::runtime::SurfaceSyncCursor& cursor, auto put, auto word, auto authorize) {
        using namespace ps5;
        using namespace ps5::runtime;
        const auto sp = site.rsp;
        if (site.service == Service::scratch) {
            const auto desc = site.output, frame = desc + 0x468, bottom = desc + 56;
            const auto op = ScratchOp(site.length);
            cpu::Registers args{.rsp = sp, .rdi = desc, .rbp = frame};
            switch (op) {
            case ScratchOp::nop:
                put(desc, std::array<uint64_t, 7>{bottom, bottom + 1024, bottom, bottom + 1024, site.source});
                put(frame, frame + 0x80);
                put(frame + 8, site.parent_return);
                args.rsi = 10;
                break;
            case ScratchOp::write:
                args.rsi = 4;
                args.r8 = desc - 4;
                args.r9 = 1;
                put(args.r8, 0u);
                put(sp + 8, std::array<uint64_t, 2>{0, 1});
                break;
            case ScratchOp::release:
                args.rsi = site.surface_sync ? 0x2d : 0x14;
                args.rcx = 1;
                args.rbp = sp + 0x48;
                put(sp + 8, std::array<uint64_t, 6>{1, 1, 0, 1, 0, 0});
                put(args.rbp, frame);
                put(args.rbp + 8, site.source + 0x1007d);
                break;
            case ScratchOp::wait:
                args.rdx = 3;
                put(sp + 8, std::array<uint64_t, 3>{1, UINT32_MAX, 0x190});
                break;
            }
            const auto before = word(desc + 16);
            authorize(args);
            if (agc_scratch(engine, args, op, desc, site.source, site.surface_sync) != before)
                throw std::runtime_error("wrong scratch append");
            return;
        }
        const auto& caller = site.callers.value();
        cpu::Registers args{.rsp = sp, .rbp = caller.rbp};
        if (site.service == Service::scratch_copy) {
            put(args.rbp, caller.parent);
            put(args.rbp + 8, caller.resume);
        }
        if (!caller.matches(args, word)) throw std::runtime_error("wrong cycle builder frame");
        const auto label = (relocated + 11) & ~uint64_t{7};
        if (site.service == Service::scratch_copy) {
            args.rdi = word(dcb + 16);
            args.rsi = site.source + 56;
            args.rdx = sizeof(scratch_words);
            put(sp + 8, std::array{dcb, args.rsi + 60, args.rsi, args.rsi + 40});
            authorize(args);
            if (!valid_scratch_copy(engine, args, dcb, base, site.source, site.surface_sync))
                throw std::runtime_error("invalid cycle scratch copy");
            allocation.pin(engine, dcb);
            relocated = services::guest_memcpy(engine.memory(), args.rdi, args.rsi, args.rdx);
            put(dcb + 16, relocated + args.rdx);
            cursor.scratch_copied();
        } else if (site.service == Service::scratch_patch) {
            const auto op = PatchOp(site.length);
            args.rdi = op == PatchOp::payload ? site.output :
                       relocated + 4 * (op == PatchOp::write ? 10 : op == PatchOp::wait ? 23 : 15);
            args.rsi = op == PatchOp::payload ? relocated : label;
            authorize(args);
            if (agc_patch(engine, args, op, relocated, site.surface_sync)) throw std::runtime_error("cycle patch failed");
        } else if (site.service == Service::acquire) {
            const bool range = site.source != 0;
            put(sp + 8, 0x190u);
            args.rdi = dcb;
            args.rsi = range;
            args.rdx = range ? 0 : 0x7fc0;
            args.rcx = range ? 0x9000 : site.surface_sync ? 0x320 : 0xc3a1;
            args.r8 = range ? label : 0x100;
            args.r9 = range ? 32 : UINT64_MAX;
            authorize(args);
            allocation.verify(engine, dcb);
            const auto before = word(dcb + 16);
            if (agc_acquire(engine, args, range ? label : 0, site.surface_sync) != before)
                throw std::runtime_error("cycle acquire failed");
            allocation.appended(range);
            cursor.acquired(range);
        } else throw std::runtime_error("unrelated cycle service");
    }
};
