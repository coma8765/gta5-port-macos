#pragma once
#include "gpu/fill_dispatch.hpp"
#include "gpu/metal/replay_writes.hpp"
#include "gpu/submission.hpp"
#include "gpu/tiled.hpp"
#include "services/direct_memory.hpp"
#include "runtime/bounded.hpp"

namespace ps5::runtime {

// An uploaded image is initial input only if the live mapping still owns
// the entire upload and the submitted queue never writes into it.
inline std::optional<LinearSampledBacking> capture_linear_upload(cpu::Engine& engine, const services::DirectMemory& direct,
                                  const gpu::SubmissionCapture& capture, const gpu::FrameCommands& frame,
                                  const LinearTextureUpload& completed) {
    using namespace gpu;
    const auto& upload = completed.range;
    if (!direct.mapped(upload.address, upload.bytes) || !engine.gpu_readable(upload.address, upload.bytes))
        throw Error{"unowned_linear_texture_upload", 0, upload.address, upload.bytes, "resource"};
    constexpr std::size_t maximum = 8 * 1024 * 1024;
    if (!upload.bytes || upload.bytes > maximum)
        throw Error{"invalid_linear_texture_extent", 0, upload.address, upload.bytes, "resource"};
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
    for (const auto* words : {&capture.commands, &capture.vertex, &capture.fragment})
        writable(words->address, words->words.size() * sizeof(Word), 0);
    for (const auto& existing : capture.resources)
        writable(existing.address, existing.bytes.size(), 0);
    Resource snapshot{upload.address, std::vector<uint8_t>(upload.bytes)};
    if (engine.memory().read(upload.address, snapshot.bytes) != cpu::CopyResult::ok)
        throw Error{"unreadable_linear_texture_upload", 0, upload.address, upload.bytes, "resource"};
    return LinearSampledBacking{*selected, std::move(snapshot)};
}
}
