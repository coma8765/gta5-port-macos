#pragma once

#import <Metal/Metal.h>
#include "cpu/fex_memory.hpp"
#include "cpu/gpu_lease.hpp"
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <unistd.h>

namespace ps5::live {

// Single registration thread. A view pins the allocation but is not a
// permission to run concurrently with the CPU. The caller owns the fence.
class SharedBufferRegistry {
    struct Entry {
        const void* identity{};
        uint64_t generation{};
        id<MTLBuffer> buffer{};
    };
    id<MTLDevice> device;
    std::array<Entry, 16> entries{};
    size_t registrations{};

    friend class UmaTransaction;
    struct Backup { id<MTLBuffer> buffer; };
    std::shared_ptr<Backup> backup;

    static bool single_region(uint8_t* base, size_t length) {
        const auto begin = reinterpret_cast<uintptr_t>(base);
        const auto page = getpagesize();
        if (begin % page || length % page || length > UINTPTR_MAX - begin) return false;
        mach_vm_address_t address = begin;
        mach_vm_size_t size = 0;
        vm_region_basic_info_data_64_t info{};
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object = MACH_PORT_NULL;
        const auto rc = mach_vm_region(mach_task_self(), &address, &size, VM_REGION_BASIC_INFO_64,
                                       reinterpret_cast<vm_region_info_t>(&info), &count, &object);
        if (object != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), object);
        return rc == KERN_SUCCESS && address <= begin && begin - address <= size &&
               length <= size - (begin - address) && info.protection == (VM_PROT_READ | VM_PROT_WRITE);
    }

public:
    explicit SharedBufferRegistry(id<MTLDevice> device) : device(device) {}
    size_t registration_count() const { return registrations; }

    struct View {
        id<MTLBuffer> buffer;
        size_t offset, size;
        uint64_t generation;
    };

    // Only opaque, four-byte aligned blit ranges. Do not accept a guest
    // extent rounded into host padding, even for a smaller subrange.
    std::optional<View> blit(const cpu::FexMemory& memory, uint64_t address, size_t size, bool write) {
        const auto span = memory.shared_span(address, size, write);
        if (!span) return {};
        return bind(*span);
    }

    std::optional<View> blit(const cpu::GpuLease& lease) {
        if (lease.address < lease.offset || lease.size > UINT64_MAX - lease.address || lease.address % 4)
            return {};
        return bind(lease);
    }

private:
    std::optional<View> bind(const auto& span) {
        if (!device.hasUnifiedMemory || !span.owner || !span.base || !span.generation || !span.size ||
            (span.offset | span.size) % 4 || span.host_length != span.guest_length ||
            span.host_length > device.maxBufferLength || span.offset > span.guest_length ||
            span.size > span.guest_length - span.offset)
            return {};
        for (const auto& item : entries) {
            if (item.identity != span.owner.get() || item.generation != span.generation) continue;
            if (item.buffer.contents != span.base || item.buffer.length != span.host_length) return {};
            return View{item.buffer, span.offset, span.size, span.generation};
        }

        if (!single_region(span.base, span.host_length)) return {};
        // The block holds an owner even if a retained command buffer
        // outlives this cache. Only Allocation's destructor calls munmap.
        auto owner = span.owner;
        auto buffer = [device newBufferWithBytesNoCopy:span.base length:span.host_length
                                              options:MTLResourceStorageModeShared
                                          deallocator:^(void*, NSUInteger) { (void)owner; }];
        if (!buffer || buffer.contents != span.base || buffer.length != span.host_length) return {};
        entries[registrations++ % entries.size()] = {owner.get(), span.generation, buffer};
        return View{buffer, span.offset, span.size, span.generation};
    }
};
}
