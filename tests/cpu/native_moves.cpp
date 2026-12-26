#include "cpu/arm_native.hpp"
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
                    s.rip, s.rsp, s.fs, s.rax, s.rdi, s.rsi, s.r9);
}
}

int main() try {
    std::array<uint8_t, 16 * 32> image;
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
    unsigned seq = 0, index, width;
    char kind, mode;
    while (std::scanf("%u %c %u %c", &index, &kind, &width, &mode) == 4) {
        ++seq;
        require(index < 16 && (width == 4 || width == 8 || width == 16), "invalid case");
        const uint64_t pc = code + index * 32;
        const auto offset = mode == 'U' ? 16384u : mode == 'M' || mode == 'D' ? 65u : 64u;
        Page seed, payload;
        for (unsigned i = 0; i < seed.size(); ++i) {
            seed[i] = uint8_t(19 * i + 23 * seq + 1);
            payload[i] = uint8_t(79 * i + 29 * seq + 7);
        }
        if (mode != 'N' && mode != 'D') {
            std::copy(payload.begin(), payload.end(), host);
            if (mode == 'G') memory.fence_gpu_pages(std::array{GpuWriteRange{data+offset, width}});
            if (mode == 'P') memory.protect(data, 16384, 4);
            std::array<uint64_t, 16> r{};
            // Unmapped tests here straddle the end of the allocation.
            r[6] = data + (mode == 'U' ? payload.size() - width + 1 : offset);
            r[9] = 4;
            const auto before = r;
            std::array<uint8_t, 256> lo{}, hi{};
            std::copy_n(seed.begin(), lo.size(), lo.begin());
            std::copy_n(seed.begin()+13, hi.size(), hi.begin());
            const auto original = lo, upper = hi;
            uint64_t current = pc + 10;
            uint32_t flags = 0x847, mxcsr = 0x1fa0;
            uint16_t dirty = 0;
            uint8_t cancel = 0;
            auto block = direct.lookup(current);
            require(block && !direct.execute(block, memory, r.data(), lo.data(), hi.data(),
                    mxcsr, dirty, flags, current, 32, 0, 0, cancel), "guard retired");
            require(!direct.rejected && !dirty && current == pc+10 && r == before &&
                    flags == 0x847 && mxcsr == 0x1fa0 && lo == original && hi == upper &&
                    std::equal(payload.begin(), payload.end(), host), "guard committed state");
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
            // Preserve all high YMM bytes, including on a narrow scalar load.
            std::copy_n(seed.begin(), 64, expected.begin()+64);
            if (kind == 'L') {
                std::fill_n(expected.begin()+96, 16, 0);
                std::copy_n(payload.begin()+offset, width, expected.begin()+96);
            }
            if (kind == 'S') std::copy_n(seed.begin()+32, width, changed.begin()+offset);
            if (kind == 'A') std::copy_n(seed.begin(), 16, expected.begin()+96);
            if (kind == 'B') std::copy_n(seed.begin()+32, 16, expected.begin()+64);
        } else require(x.reason == Reason::fault && (mode == 'U' || mode == 'P' || mode == 'M'),
                       "unexpected refusal");
        for (auto* cpu : {oracle.get(), native.get()}) {
            Page got;
            cpu->read(inputs, got);
            require(got == expected, "YMM or canary mismatch");
            cpu->read(data, got);
            require(got == changed, "memory or canary mismatch");
        }
    }
    require(seq, "missing cases");
} catch (const std::exception& e) {
    std::fprintf(stderr, "native_moves %s\n", e.what());
    return 1;
}
