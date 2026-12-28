#include "shared_buffer_registry.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <sys/mman.h>

using ps5::cpu::FexMemory;
using ps5::live::SharedBufferRegistry;
using Clock = std::chrono::steady_clock;

namespace {
void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

void probe(id<MTLDevice> device, std::weak_ptr<const void>& lifetime) {
    FexMemory memory;
    SharedBufferRegistry registry(device);
    const size_t page = getpagesize();
    constexpr uint64_t base = 0x100000;
    auto* bytes = memory.map(base, 2 * page, 6);
    lifetime = memory.shared_span(base, 4, true).value().owner;
    check(!registry.blit(memory, base, 0, false) &&
          !registry.blit(memory, base + 1, 4, true) &&
          !registry.blit(memory, base, 3, true) &&
          !registry.blit(memory, base + 2 * page - 4, 8, true) &&
          !registry.blit(memory, base, SIZE_MAX - 3, false), "invalid extent");
    // Force a real VM boundary within a separate allocation.
    auto* split = memory.map(2 * base, 2 * page, 6);
    check(mprotect(split + page, page, PROT_READ) == 0, "split host pages");
    check(!registry.blit(memory, 2 * base, 4, false), "split host region admitted");
    if (page > 4096) {
        memory.map(3 * base, 4096, 6);
        check(!registry.blit(memory, 3 * base, 4, false), "host padding admitted");
    }

    const auto start = Clock::now();
    const auto input = registry.blit(memory, base + 4, page, false).value();
    const auto registered = Clock::now();
    check(input.buffer.contents == bytes && input.offset == 4 && input.size == page, "wrong binding");
    constexpr unsigned repetitions = 10000;
    for (unsigned i = 0; i < repetitions; ++i) {
        const auto other = registry.blit(memory, base + page, page, true).value();
        check(input.buffer == other.buffer && other.offset == page && other.size == page, "missed reuse");
    }
    const auto end = Clock::now();
    check(registry.registration_count() == 1, "steady-state allocation");
    const auto ns = [](auto elapsed) { return std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count(); };
    std::printf("first_ns=%lld reuse_mean_ns=%lld lookups=%u registrations=%zu\n",
                ns(registered - start), ns(end - registered) / repetitions, repetitions, registry.registration_count());

    std::fill_n(bytes, 2 * page, 0xab);
    for (size_t i = 4; i < 4 + page; ++i) bytes[i] = uint8_t(i);
    auto queue = [device newCommandQueue];
    auto commands = [queue commandBuffer];
    auto encoder = [commands blitCommandEncoder];
    auto scratch = [device newBufferWithLength:page options:MTLResourceStorageModeShared];
    const auto output = registry.blit(memory, base + 8, page - 8, true).value();
    check(encoder && scratch, "blit allocation");
    [encoder copyFromBuffer:input.buffer sourceOffset:input.offset toBuffer:scratch destinationOffset:0 size:input.size];
    [encoder fillBuffer:output.buffer range:NSMakeRange(output.offset, output.size) value:0xcd];
    [encoder endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    check(commands.status == MTLCommandBufferStatusCompleted, "GPU error");
    for (size_t i = 0; i < page; ++i)
        check(static_cast<uint8_t*>(scratch.contents)[i] == uint8_t(i + 4), "CPU to GPU mismatch");
    for (size_t i = 0; i < 2 * page; ++i) {
        const auto expected = i < 4 || i >= 4 + page ? 0xab : i >= 8 && i < page ? 0xcd : uint8_t(i);
        check(bytes[i] == expected, "GPU to CPU mismatch or guard modified");
    }

    memory.protect(base, 2 * page, 4);
    check(!registry.blit(memory, base, 4, true), "stale write permission");
    const auto read = registry.blit(memory, base, 4, false).value();
    check(read.generation != input.generation && read.buffer != input.buffer, "stale generation");
    memory.unmap_data(base, 2 * page, [] {});
    check(!lifetime.expired(), "unmap released retained backing");
    auto* fresh = memory.map(base, 2 * page, 6);
    const auto replacement = registry.blit(memory, base, 4, true).value();
    check(replacement.buffer.contents == fresh && fresh != bytes && fresh[0] == 0, "address reuse");
    memory.unmap_data(base, 4096, [] {});
    check(!registry.blit(memory, base + 4096, 4, true), "sliced region admitted");
}
}

int main() try {
    std::weak_ptr<const void> lifetime;
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device.hasUnifiedMemory) return 77;
        probe(device, lifetime);
    }
    check(lifetime.expired(), "leaked shared backing");
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
