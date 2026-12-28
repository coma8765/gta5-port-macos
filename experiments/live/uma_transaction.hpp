#pragma once

#include "shared_buffer_registry.hpp"
#include <cstring>

namespace ps5::live {

// The caller must hold the exclusive fence through commit or rollback,
// and join all GPU work before either operation (including destruction).
class UmaTransaction {
    std::shared_ptr<SharedBufferRegistry::Backup> backup;

    UmaTransaction(const cpu::GpuLease& span, SharedBufferRegistry::View binding)
        : lease(span), view(binding) {}

public:
    const cpu::GpuLease lease;
    const SharedBufferRegistry::View view;

    UmaTransaction(const UmaTransaction&) = delete;
    UmaTransaction& operator=(const UmaTransaction&) = delete;
    ~UmaTransaction() { rollback(); }

    static std::shared_ptr<UmaTransaction> prepare(SharedBufferRegistry& registry,
                                                   id<MTLCommandQueue> queue,
                                                   const cpu::GpuLease& lease) try {
        if (!queue || queue.device != registry.device) return {};
        const auto view = registry.blit(lease);
        if (!view) return {};
        // Only reuse an idle snapshot. An outstanding transaction keeps
        // its own storage even if the registry is replaced or destroyed.
        auto& slot = registry.backup;
        if (slot.use_count() != 1 || slot->buffer.length < view->size) {
            auto buffer = [queue.device newBufferWithLength:view->size options:MTLResourceStorageModeShared];
            if (!buffer.contents) return {};
            slot = std::make_shared<SharedBufferRegistry::Backup>();
            slot->buffer = buffer;
        }
        auto commands = [queue commandBuffer];
        auto blit = [commands blitCommandEncoder];
        if (!blit) return {};
        [blit copyFromBuffer:view->buffer sourceOffset:view->offset
                    toBuffer:slot->buffer destinationOffset:0 size:view->size];
        [blit endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.status != MTLCommandBufferStatusCompleted) return {};
        auto result = std::shared_ptr<UmaTransaction>(new UmaTransaction(lease, *view));
        result->backup = slot;
        return result;
    } catch (const std::bad_alloc&) {
        return {};
    }

    void commit() noexcept { backup.reset(); }

    void rollback() noexcept {
        if (!backup) return;
        std::memcpy(lease.data(), backup->buffer.contents, lease.size);
        backup.reset();
    }
};
}
