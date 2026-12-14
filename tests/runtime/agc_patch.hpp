#pragma once
#include "runtime/agc_patch.hpp"

inline void test_agc_patch_variant(bool surface) {
    using namespace ps5;
    using runtime::PatchOp;
    constexpr uint64_t out = 0x40000, page = 16384, buffer = 0x123400010000ull;
    auto engine = cpu::unicorn();
    engine->map(out, page, 6);
    engine->map(buffer, page, 6);
    using Bytes = std::array<uint8_t, sizeof(runtime::scratch_words)>;
    using Pointer = std::array<uint8_t, 8>;
    for (uint64_t base : {buffer + 0xe4, buffer + 0x200}) {
        const uint64_t label = base + (base % 8 ? 4 : 8);
        const uint32_t lo = uint32_t(label), hi = uint32_t(label >> 32);
        uint64_t address = 0xfeedface;
        auto words = runtime::scratch_words;
        if (surface) words[16] = 0x52d;
        engine->write(base, std::bit_cast<Bytes>(words));
        engine->write(out, std::bit_cast<Pointer>(address));
        const cpu::Registers payload{.rdi = out, .rsi = base};
        const cpu::Registers write{.rdi = base + 40, .rsi = label};
        const cpu::Registers wait{.rdi = base + 92, .rsi = label};
        const cpu::Registers release{.rdi = base + 60, .rsi = label};
        auto verify = [&] {
            Bytes packet{};
            Pointer result{};
            engine->read(base, packet);
            engine->read(out, result);
            if (packet != std::bit_cast<Bytes>(words) || std::bit_cast<uint64_t>(result) != address)
                throw std::runtime_error("AGC patch mismatch");
        };
        auto reject = [&](PatchOp op, cpu::Registers args, bool mismatch = false) {
            try {
                runtime::agc_patch(*engine, args, op, base, surface != mismatch);
            } catch (const std::runtime_error&) {
                verify();
                return;
            }
            throw std::runtime_error("invalid AGC patch accepted");
        };
        auto apply = [&](PatchOp op, cpu::Registers args) {
            // A guest mutation anywhere in the template must invalidate this stage.
            for (size_t i = 0; i < words.size(); ++i) {
                words[i] ^= 1;
                engine->write(base, std::bit_cast<Bytes>(words));
                reject(op, args);
                words[i] ^= 1;
            }
            engine->write(base, std::bit_cast<Bytes>(words));
            reject(op, args, true);
            if (runtime::agc_patch(*engine, args, op, base, surface))
                throw std::runtime_error("AGC patch failed");
        };
        if (base == buffer + 0xe4) {
            reject(PatchOp::payload, payload);
            engine->protect_data(buffer, page, 6);
        }
        reject(PatchOp::payload, {.rdi = label, .rsi = base});
        reject(PatchOp::payload, {.rdi = out, .rsi = base, .rdx = 1});
        reject(PatchOp::payload, {.rdi = out + page, .rsi = base});
        apply(PatchOp::payload, payload);
        address = base + 4;
        verify();
        reject(PatchOp::wait, wait);
        reject(PatchOp::write, {.rdi = write.rdi, .rsi = label + 8});
        engine->protect_data(buffer, page, 4);
        reject(PatchOp::write, write);
        engine->protect_data(buffer, page, 6);
        apply(PatchOp::write, write);
        words[12] = lo;
        words[13] = hi;
        verify();
        reject(PatchOp::write, write);
        reject(PatchOp::release, release);
        reject(PatchOp::wait, {.rdi = wait.rdi + 16, .rsi = label});
        apply(PatchOp::wait, wait);
        words[25] = 0xc8010000u | hi;
        words[26] = lo;
        words[29] = lo;
        words[30] = hi;
        verify();
        apply(PatchOp::release, release);
        words[18] = lo;
        words[19] = hi;
        verify();
        reject(PatchOp::release, release);
    }
}

inline void test_agc_patch() {
    test_agc_patch_variant(false);
    test_agc_patch_variant(true);
}
