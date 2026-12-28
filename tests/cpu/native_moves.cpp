#include "cpu/arm_native.hpp"
#include "cpu/gpu_lease.hpp"
#include <cstdlib>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <tuple>

using namespace ps5::cpu;
using namespace std::chrono_literals;
namespace {
constexpr uint64_t code = 0x1620000, inputs = code + 0x4000, data = inputs + 0x4000;
using Page = std::array<uint8_t, 16384>;

void require(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}
auto observation(const Exit& e) {
    const auto& s = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address,
                    s.rip, s.rsp, s.fs, s.rax, s.rdi, s.r11, s.rsi, s.rdx,
                    s.rcx, s.r8, s.r9, s.rbp);
}
}

int main() try {
    std::array<uint8_t, 24 * 32> image;
    require(std::fread(image.data(), 1, image.size(), stdin) == image.size(), "short image");
    // Inspect the native side exit before the fallback can retry the move.
    arm_native::Dispatcher direct;
    FexMemory memory;
    std::copy(image.begin(), image.end(), memory.map(code, 4096, 5));
    auto* host = memory.map(data, 16384, 6);
    auto oracle = unicorn(), native = fexcore();
    enable_native_instruction_guard(*native);
    for (auto* cpu : {oracle.get(), native.get()}) {
        cpu->map(code, 4096, 5);
        cpu->write(code, image);
        cpu->map(inputs, 16384, 6);
        cpu->map(data, 16384, 6);
        cpu->protect_data(data, 16384, 6);
    }
    const bool arena = std::getenv("PS5_EXPERIMENT_ARM_DIRECT_MEMORY") != nullptr;
    if (arena) {
        native->protect_data(inputs, 16384, 6);
        const auto a = pin_gpu(*native, inputs, 1, false).value();
        const auto b = pin_gpu(*native, data, 1, true).value();
        require(reinterpret_cast<uintptr_t>(a.data()) + (data - inputs) ==
                reinterpret_cast<uintptr_t>(b.data()), "missing arena backing");
        *b.data() = 67;
        std::array<uint8_t, 1> byte{};
        native->read(data, byte);
        require(byte.front() == 67, "GPU lease not visible to service");
    }
    unsigned seq = 0, index, width, length;
    char kind, mode;
    while (std::scanf("%u %c %u %c %u", &index, &kind, &width, &mode, &length) == 5) {
        ++seq;
        require(index < image.size()/32 && (width == 4 || width == 8 || width == 16), "invalid case");
        const uint64_t pc = code + index * 32;
        const auto offset = mode == 'U' ? 16384u : mode == 'M' || mode == 'D' ? 65u : 64u;
        Page seed, payload;
        for (unsigned i = 0; i < seed.size(); ++i) {
            seed[i] = uint8_t(19 * i + 23 * seq + 1);
            payload[i] = uint8_t(79 * i + 29 * seq + 7);
        }
        const unsigned dst = kind == 'B' || kind == 'I' ? 0 : 8;
        auto expected_move = [&](uint8_t* x0, uint8_t* x8, uint8_t* upper, Page& changed) {
            if (kind == 'S') {
                std::copy_n(x8, width, changed.begin()+offset);
                return;
            }
            std::fill_n(upper, 16, 0);
            switch (kind) {
            case 'L':
                std::fill_n(x8, 16, 0);
                std::copy_n(payload.begin()+offset, width, x8);
                break;
            case 'Q':
                for (unsigned i = 0; i < 16; ++i) x8[i] = payload[offset+i%8];
                break;
            case 'V':
                for (unsigned i = 0; i < 16; ++i) x8[i] &= ~x0[i];
                break;
            case 'A': std::copy_n(x0, 16, x8); break;
            case 'B': std::copy_n(x8, 16, x0); break;
            case 'I': break;
            default: throw std::runtime_error("unknown vector operation");
            }
        };
        // A cut before the move leaves both seeded banks untouched. A
        // cut just after it must publish the same state as a longer run.
        for (unsigned budget : {0,1,32}) {
            std::copy(payload.begin(), payload.end(), host);
            if (mode == 'G') memory.fence_gpu_pages(std::array{GpuWriteRange{data+offset, width}});
            if (mode == 'P') memory.protect(data, 16384, 4);
            std::array<uint64_t, 16> r{};
            for (unsigned i = 0; i < r.size(); ++i) r[i] = 0x123456789abcdef0ull + i;
            // Unmapped tests here straddle the end of the allocation.
            r[6] = data + (mode == 'U' ? payload.size() - width + 1 : offset);
            r[9] = 4;
            const auto before = r;
            std::array<uint8_t, 256> lo{}, hi{};
            std::copy_n(seed.begin(), lo.size(), lo.begin());
            std::copy_n(seed.begin()+13, hi.size(), hi.begin());
            auto low = lo, high = hi;
            uint64_t current = pc + 10;
            uint32_t flags = 0x847, mxcsr = 0x1fa0;
            uint16_t dirty = 0;
            uint8_t cancel = 0;
            auto block = direct.lookup(current);
            require(block, "missing move");
            const auto count = direct.execute(block, memory, r.data(), lo.data(), hi.data(),
                                               mxcsr, dirty, flags, current, budget, 0, 0, cancel);
            const bool valid = budget && (mode == 'N' || mode == 'D');
            auto changed = payload;
            if (valid) expected_move(low.data(), low.data()+128, high.data()+dst*16, changed);
            require(!direct.rejected && count == unsigned(valid) && current == pc+10+(valid ? length : 0) &&
                    r == before && flags == 0x847 && mxcsr == 0x1fa0 && !cancel &&
                    dirty == (valid && kind != 'S' ? 1u << dst : 0) && lo == low && hi == high &&
                    std::equal(changed.begin(), changed.end(), host), "incorrect direct move state");
            if (mode == 'G') memory.release_gpu_pages();
            if (mode == 'P') memory.protect(data, 16384, 6);
        }
        const auto limit = std::chrono::steady_clock::now() + 3s;
        auto run = [&](Engine& cpu) {
            cpu.write(inputs, seed);
            cpu.write(data, payload);
            auto id = create_constructor(cpu, {.rip=pc, .rdi=inputs, .rsi=data+offset, .r9=4});
            auto start = cpu.run(id, 32, limit);
            require(start.reason == Reason::service && start.state.rip == pc + 10, "seed");
            unsigned joins = 0;
            if (mode == 'P') cpu.protect_data(data, 16384, 4);
            if (mode == 'G') {
                auto fence = GpuWriteRange{data+offset, width};
                require(cpu.defer_gpu_writes({&fence, 1}, [&] { ++joins; }), "fence");
            }
            auto moved = cpu.run(id, 32, limit);
            if (mode == 'P') cpu.protect_data(data, 16384, 6);
            if (mode == 'G') require(joins == 1, "GPU handoff");
            if (moved.reason == Reason::service)
                require(cpu.run(id, 32, limit).reason == Reason::service, "dump");
            return moved;
        };
        const auto x = run(*oracle), y = run(*native);
        require(observation(x) == observation(y), "move exit mismatch");
        native->profile_frame(seq);
        Page expected = seed, changed = payload;
        if (mode == 'U' || mode == 'P') require(x.reason == Reason::fault, "missed fault");
        if (x.reason == Reason::service) {
            // The VEX destination clears YMMH even for a register self-copy.
            std::copy_n(seed.begin(), 64, expected.begin()+64);
            expected_move(expected.data()+64, expected.data()+96, expected.data()+(dst ? 112 : 80), changed);
        } else require(x.reason == Reason::fault && (mode == 'U' || mode == 'P' || mode == 'M'),
                       "unexpected refusal");
        for (auto* cpu : {oracle.get(), native.get()}) {
            Page got;
            cpu->read(inputs, got);
            require(got == expected, "YMM or canary mismatch");
            cpu->read(data, got);
            require(got == changed, "memory or canary mismatch");
            if (arena && cpu == native.get()) {
                const auto lease = pin_gpu(*cpu, data, got.size(), false).value();
                require(std::equal(got.begin(), got.end(), lease.data()), "stale GPU lease");
            }
        }
    }
    require(seq, "missing cases");
} catch (const std::exception& e) {
    std::fprintf(stderr, "native_moves %s\n", e.what());
    return 1;
}
