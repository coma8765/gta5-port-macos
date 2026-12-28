#pragma once
#include "cpu/arm_capture_refresh.hpp"
#include "gpu/fill_dispatch.hpp"
#include "gpu/metal/replay_writes.hpp"
#include "gpu/submission.hpp"
#include "gpu/tiled.hpp"
#include "services/direct_memory.hpp"
#include "runtime/bounded.hpp"

namespace ps5::runtime {
inline constexpr size_t max_linear_capture_bytes = 32 * 1024 * 1024;

// An uploaded image is initial input only if the live mapping still owns
// the entire upload and the submitted queue never writes into it.
inline std::optional<LinearSampledBacking> capture_linear_upload(cpu::Engine& engine, const services::DirectMemory& direct,
                                  const gpu::SubmissionCapture& capture, const gpu::FrameCommands& frame,
                                  const LinearTextureUpload& completed,
                                  std::optional<gpu::BufferRange> descriptor_dcb = {}, bool borrow = false) {
    using namespace gpu;
    const auto& upload = completed.range;
    if (!upload.bytes || upload.bytes > max_linear_capture_bytes)
        throw Error{"invalid_linear_texture_extent", 0, upload.address, upload.bytes, "resource"};
    // A descriptor-derived view may occupy part of a live GPU allocation.
    // Preserve exact allocation identity for the recorded startup upload.
    const bool owned = descriptor_dcb ? direct.gpu_contains(upload.address, upload.bytes)
                                      : direct.mapped(upload.address, upload.bytes);
    if (!owned || !engine.gpu_readable(upload.address, upload.bytes))
        throw Error{"unowned_linear_texture_upload", 0, upload.address, upload.bytes, "resource"};
    std::optional<std::array<Word, 8>> selected;
    metal::ReplayWrites sync_writes;
    const BufferExtent image{upload.address, 0, 0, upload.bytes};
    auto writable = [&](Address base, std::size_t bytes, std::size_t offset) {
        if (bytes && fill_overlaps(image, base, bytes))
            throw Error{"linear_texture_has_gpu_writer", offset, upload.address, upload.bytes, "resource"};
    };
    for (const auto& event : frame.events) {
        if (const auto* command = std::get_if<CommandEvent>(&event)) {
            if (command->kind == CommandKind::draw) {
                std::array<Word, 8> descriptor{};
                for (Word i = 0; i < descriptor.size(); ++i)
                    descriptor[i] = command->get(0x2c0c + i).value_or(0);
                const Address address = (Address(descriptor[0]) << 8) | (Address(descriptor[1] & 255) << 40);
                if (address == upload.address) {
                    const auto width = 1 + (descriptor[1] >> 30) + ((descriptor[2] & 4095) << 2);
                    const auto height = 1 + (descriptor[2] >> 14);
                    if (descriptor[1] != 0xc3800000 || (descriptor[2] & 0x3000) ||
                        descriptor[3] != 0xd0000fac || descriptor[4] || descriptor[5] != 0x700000 ||
                        descriptor[6] || descriptor[7] || width % 64 ||
                        uint64_t(width) * 4 != completed.row_bytes ||
                        std::size_t(width) * height * 4 != upload.bytes ||
                        (selected && *selected != descriptor))
                        throw Error{"invalid_linear_texture_descriptor", command->offset, address, upload.bytes, "resource"};
                    selected = descriptor;
                }
                const auto target = tiled_target(*command, TiledFormatPolicy::compiled);
                writable(target.address, target.size, command->offset);
            } else {
                const auto target = FillDispatch(*command, FillBudget::ordered_frame).destination();
                writable(target.address, target.size, command->offset);
            }
        } else {
            sync_writes.observe(std::get<SyncEvent>(event));
        }
    }
    if (!selected) return {};
    sync_writes.require_unchanged(upload.address, upload.bytes, capture.commands.words.size());
    if (descriptor_dcb) writable(descriptor_dcb->address, descriptor_dcb->bytes, 0);
    for (const auto* words : {&capture.commands, &capture.vertex, &capture.fragment})
        writable(words->address, words->words.size() * sizeof(Word), 0);
    for (const auto& existing : capture.resources)
        writable(existing.address, existing.bytes.size(), 0);
    if (borrow) {
        if (auto lease = cpu::pin_gpu(engine, upload.address, upload.bytes, false))
            return LinearSampledBacking{*selected, {upload.address, {}}, std::move(lease)};
    }
    Resource snapshot{upload.address, PS5_CAPTURE_STORAGE(std::vector<uint8_t>(upload.bytes))};
    if (engine.memory().read(upload.address, snapshot.bytes) != cpu::CopyResult::ok)
        throw Error{"unreadable_linear_texture_upload", 0, upload.address, upload.bytes, "resource"};
    return LinearSampledBacking{*selected, std::move(snapshot)};
}

// Continuing draws can sample more than the startup atlas. Establish each
// image from the reduced guest descriptor and the complete live allocation.
// The existing capture check proves that it is input-only for this DCB.
inline std::vector<LinearSampledBacking> capture_linear_sampled_backings(
        cpu::Engine& engine, const services::DirectMemory& direct, const gpu::SubmissionCapture& capture,
        const gpu::FrameCommands& frame, const std::optional<LinearTextureUpload>& startup_upload,
        gpu::BufferRange dcb, bool borrow = false) {
    using namespace gpu;
    constexpr size_t max_images = 8;
    std::vector<LinearSampledBacking> backings;
    size_t remaining = max_linear_capture_bytes;
    for (const auto& event : frame.events) {
        const auto* draw = std::get_if<CommandEvent>(&event);
        if (!draw || draw->kind != CommandKind::draw || draw->get(0x2c0f) != 0xd0000fac) continue;
        std::array<Word, 8> descriptor{};
        for (Word i = 0; i < descriptor.size(); ++i) descriptor[i] = draw->get(0x2c0c + i).value_or(0);
        const Address address = (Address(descriptor[0]) << 8) | (Address(descriptor[1] & 255) << 40);
        const auto existing = std::ranges::find_if(backings, [&](const auto& entry) {
            return entry.resource.address == address;
        });
        if (existing != backings.end()) {
            if (existing->descriptor != descriptor)
                throw Error{"invalid_linear_texture_descriptor", draw->offset, address, 0, "resource"};
            continue;
        }
        const uint64_t width = 1 + (descriptor[1] >> 30) + ((descriptor[2] & 4095) << 2);
        const uint64_t height = 1 + (descriptor[2] >> 14);
        const auto bytes = width * height * 4;
        if (backings.size() == max_images || bytes > remaining)
            throw Error{"linear_sampled_backing_budget", draw->offset, address, bytes, "resource"};
        const LinearTextureUpload extent{{address, bytes}, width * 4};
        const bool recorded_upload = startup_upload && startup_upload->range.address == address;
        auto backing = capture_linear_upload(engine, direct, capture, frame, recorded_upload ? *startup_upload : extent,
                                             recorded_upload ? std::nullopt : std::optional{dcb}, borrow);
        if (!backing) throw Error{"missing_linear_sampled_backing", draw->offset, address, bytes, "resource"};
        remaining -= backing->payload().size();
        backings.push_back(std::move(*backing));
    }
    return backings;
}
}
