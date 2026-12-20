#include "ps5/cpu.hpp"
#import <Metal/Metal.h>

#include <array>
#include <chrono>
#include <string_view>

using namespace ps5::cpu;
using namespace std::chrono_literals;

int main() try {
    @autoreleasepool {
        auto engine = unicorn();
        constexpr uint64_t page = 16384, code = 0x400000, output = 0x100000;
        engine->map(code, page, 5);
        engine->map(output, page, 6);
        engine->protect_data(output, page, 6);
        // Poll the frame ticket, store its low byte in independent next-frame
        // memory, then read the actual GPU output.
        engine->write(code, std::array<uint8_t, 11>{
            0x48, 0x8b, 0x47, 0x18, 0x88, 0x47, 0x10, 0x0f, 0xb6, 0x07, 0xcc});
        auto thread = engine->create({.rip = code, .rdi = output});

        auto device = MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        auto queue = [device newCommandQueue];
        auto commands = [queue commandBuffer];
        auto gate = [device newSharedEvent];
        auto bytes = [device newBufferWithLength:16 options:MTLResourceStorageModeShared];
        if (!commands || !gate || !bytes) return 1;
        // Force the CPU-before-completion ordering without depending on device speed.
        [commands encodeWaitForEvent:gate value:1];
        auto blit = [commands blitCommandEncoder];
        [blit fillBuffer:bytes range:NSMakeRange(0, 16) value:42];
        [blit endEncoding];

        unsigned joins = 0;
        constexpr std::array writes{GpuWriteRange{output, 16}, GpuWriteRange{output + 24, 8, 7}};
        if (!engine->defer_gpu_writes(writes, [&] {
            ++joins;
            gate.signaledValue = 1;
            [commands waitUntilCompleted];
            if (commands.status != MTLCommandBufferStatusCompleted)
                throw std::runtime_error("metal_blit_failed");
            engine->write(output, {static_cast<const uint8_t*>(bytes.contents), 16});
        })) return 1;
        [commands commit];
        const auto stop = engine->run(thread, 8, std::chrono::steady_clock::now() + 2s, code + 7);
        std::array<uint8_t, 1> independent{};
        engine->read(output + 16, independent);
        if (stop.reason != Reason::stopped || independent[0] != 7 || joins || gate.signaledValue) {
            gate.signaledValue = 1;
            return 1;
        }
        const auto result = engine->run(thread, 8, std::chrono::steady_clock::now() + 2s);
        engine->finish_gpu_writes();
        if (joins != 1 || result.reason != Reason::service || result.state.rax != 42) return 1;
    }
    return 0;
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
