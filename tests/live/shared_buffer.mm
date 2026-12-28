#include "direct_flip.hpp"
#include "uma_transaction.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <sys/mman.h>

using ps5::cpu::FexMemory;
using ps5::live::SharedBufferRegistry;
using ps5::live::UmaTransaction;
using Clock = std::chrono::steady_clock;

namespace {
using ps5::runtime::live_profile::DirectFlip;
using ps5::runtime::live_profile::direct_flip_mode;
constexpr ps5::gpu::TiledSurface flip{0x100000, 2048, 2048, 16u << 20};
static_assert(direct_flip_mode(flip, nullptr, nullptr) == DirectFlip::fenced);
static_assert(direct_flip_mode(flip, "0", "1") == DirectFlip::staged);
static_assert(direct_flip_mode(flip, "invalid", nullptr) == DirectFlip::staged);
static_assert(direct_flip_mode(flip, nullptr, "0") == DirectFlip::synchronous);
static_assert(direct_flip_mode(flip, "1", "1") == DirectFlip::fenced);
static_assert(direct_flip_mode({flip.address, 2047, 2048, flip.size}, nullptr, nullptr) == DirectFlip::staged);
static_assert(direct_flip_mode({flip.address, 2048, 1024, flip.size / 2}, "1", nullptr) == DirectFlip::staged);
static_assert(direct_flip_mode({flip.address, 2048, 2048, flip.size, ps5::gpu::TiledPixelFormat::rg16_float},
                               nullptr, nullptr) == DirectFlip::staged);


void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

void transactions(id<MTLDevice> device, std::weak_ptr<const void>& lifetime) {
    FexMemory memory;
    constexpr uint64_t base = 0x200000;
    const size_t page = getpagesize();
    auto* data = memory.map(base, page, 6);
    for (size_t i = 0; i < page; ++i) data[i] = uint8_t(i);
    auto queue = [device newCommandQueue];
    auto pin = [&](uint64_t address) {
        const auto s = memory.shared_span(address, 256, true).value();
        return ps5::cpu::GpuLease{s.owner, s.generation, address, s.host_length, s.guest_length,
                                  s.offset, s.size, s.base};
    };
    std::shared_ptr<UmaTransaction> pending;
    {
        SharedBufferRegistry registry(device);
        auto lease = pin(base + 16);
        lifetime = lease.owner;
        check(!UmaTransaction::prepare(registry, nil, lease), "missing backup queue accepted");
        auto invalid = lease;
        invalid.size = page;
        check(!UmaTransaction::prepare(registry, queue, invalid), "overlong backup accepted");
        pending = UmaTransaction::prepare(registry, queue, lease);
        check(pending && pending->view.offset == 16, "failed to snapshot output");

        // Simulate partial GPU progress followed by cancellation.
        auto commands = [queue commandBuffer];
        auto encoder = [commands blitCommandEncoder];
        check(encoder != nil, "missing partial writer");
        [encoder fillBuffer:pending->view.buffer range:NSMakeRange(16, 128) value:0xff];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        check(commands.status == MTLCommandBufferStatusCompleted && data[16] == 0xff, "partial write failed");

        // A second outstanding snapshot must not overwrite the first.
        auto other = UmaTransaction::prepare(registry, queue, pin(base + 512));
        check(bool(other), "second snapshot failed");
        data[512] = 42;
        other->rollback();
        check(data[512] == 0, "explicit rollback missed");
        data[512] = 43;
        other->rollback();
        check(data[512] == 43, "duplicate rollback");
        auto successful = UmaTransaction::prepare(registry, queue, pin(base + 512));
        check(bool(successful), "snapshot reuse failed");
        data[512] = 44;
        successful->commit();
        successful->commit();
        successful->rollback();
    }
    pending.reset(); // RAII rollback after the registry has been destroyed
    for (size_t i = 0; i < page; ++i)
        check(data[i] == (i == 512 ? 44 : uint8_t(i)), "rollback damaged bytes or lost committed output");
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
    std::weak_ptr<const void> lifetime, transaction_lifetime;
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device.hasUnifiedMemory) return 77;
        probe(device, lifetime);
        transactions(device, transaction_lifetime);
    }
    check(lifetime.expired() && transaction_lifetime.expired(), "leaked shared backing");
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
