#include "services/video_buffers.hpp"
#include "runtime/submission_registration.hpp"
#include "../gpu/ordered_fixture.hpp"

#include <algorithm>
#include <string_view>

using namespace ps5;
using namespace ps5::services;

namespace {
void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void binding() {
    constexpr uint64_t trap = 0x4000;
    loader::Binding b{};
    b.type = 7;
    b.value = trap;
    b.symbol = "rKBUtgRrtbk#A#B";
    b.required = {"libSceVideoOut.prx", 0x209, "257/1", loader::SymbolKind::function, b.symbol};
    b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, trap};
    b.decision = loader::BindingDecision::bound;
    check(video_buffers_binding(b, trap), "unrecognized registration");
    check(!video_buffers_binding(b, trap + 1), "accepted wrong trap");
    b.required.version = "257/2";
    check(!video_buffers_binding(b, trap), "accepted different version");
    b.required.version = "257/1";
    b.selected->identity.module = "libSceAgc.prx";
    check(!video_buffers_binding(b, trap), "accepted wrong provider");
    b.selected->identity.module = "libSceVideoOut.prx";
    b.symbol = b.selected->identity.identifier = b.required.identifier = "PjS5uASwcV8#A#B";
    check(!video_buffers_binding(b, trap), "accepted setter");
}

constexpr uint64_t first = 0x20000000, footprint = 33423360, second = first + footprint;
constexpr uint64_t descriptors = 8, attributes = 80;
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 160> bytes{};
    uint64_t denied{};
    unsigned writes{};

    void address(size_t slot, uint64_t value) {
        const auto raw = std::bit_cast<std::array<uint8_t, 8>>(value);
        std::copy(raw.begin(), raw.end(), bytes.begin() + descriptors + slot * 32);
    }

    Memory() {
        address(0, first);
        address(1, second);
        bytes[attributes + 13] = 15;
        bytes[attributes + 16] = 0x70;
        bytes[attributes + 17] = 8;
        bytes[attributes + 35] = 0x22;
        bytes[attributes + 39] = 0x80;
    }

    cpu::CopyResult read(uint64_t at, std::span<uint8_t> out) override {
        if (at > bytes.size() || out.size() > bytes.size() - at) return cpu::CopyResult::unmapped;
        if (denied >= at && denied < at + out.size()) return cpu::CopyResult::protected_access;
        std::copy_n(bytes.data() + at, out.size(), out.data());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t, std::span<const uint8_t>) override {
        ++writes;
        return cpu::CopyResult::protected_access;
    }
};

struct Args {
    uint64_t handle{1}, set{}, start{}, buffers{descriptors}, count{2}, attribute{attributes};
    uint64_t category{}, option{};
};

void metadata_coverage(VideoBuffers::Registration group) {
    using Write = VideoBuffers::MetadataWrite;
    constexpr uint64_t page = 4096, bytes = 40 * page, base = 0x40000000;
    // Guest slots 13..15 are packed in reverse color order. Slot 14 has
    // its own display metadata, independent of the color allocation.
    const std::array whole{Write{base, bytes}};
    auto reject = [&](uint64_t slot, uint64_t color, std::span<const Write> writes,
                      std::string_view reason) {
        try { group.validate_metadata_overwrite(slot, color, writes); }
        catch (const std::runtime_error& error) {
            check(error.what() == reason, "unexpected metadata overwrite rejection");
            return;
        }
        throw std::runtime_error("accepted invalid metadata overwrite");
    };
    constexpr auto mismatch = "video_metadata_slot_mismatch";
    constexpr auto invalid = "invalid_video_metadata_write";
    constexpr auto gap = "incomplete_video_metadata";
    reject(14, second, whole, mismatch); // no metadata on the plain registration
    group.metadata = {base + bytes, base, base + 2 * bytes};
    const auto before = group;
    group.validate_metadata_overwrite(14, second, whole);
    group.validate_metadata_overwrite(15, first, std::array{Write{base + 2 * bytes, bytes}});
    reject(12, second, whole, mismatch);
    reject(16, second, whole, mismatch);
    reject(14, first, whole, mismatch);
    reject(14, second, std::array{Write{base + bytes, bytes}}, invalid);

    std::array<Write, 40> pages{};
    for (size_t i = 0; i < pages.size(); ++i)
        pages[i] = {base + (pages.size() - 1 - i) * page, page};
    group.validate_metadata_overwrite(14, second, pages);
    check(pages.front().address == base + bytes - page, "reordered caller's metadata writes");
    reject(14, second, std::span(pages).subspan(1), gap); // missing final page
    pages[7] = pages[8]; // same total byte count, one interior hole
    reject(14, second, pages, gap);
    reject(14, second, {}, gap);
    reject(14, second, std::array{Write{base, bytes - 1}}, gap);
    reject(14, second, std::array{whole[0], Write{base, 0}}, invalid);
    reject(14, second, std::array{whole[0], Write{base + bytes, 1}}, invalid);
    reject(14, second, std::array{Write{base - 1, bytes + 1}}, invalid);
    reject(14, second, std::array{Write{base, UINT64_MAX}}, invalid);
    group.validate_metadata_overwrite(14, second,
        std::array{Write{base + page - 1, bytes - page + 1}, Write{base, page}});
    check(group == before, "metadata coverage changed registration");

    // A partial second 512-wide block still needs its own page.
    auto attr = std::bit_cast<std::array<uint32_t, 20>>(group.attribute);
    attr[3] = 513;
    attr[4] = 512;
    group.attribute = std::bit_cast<decltype(group.attribute)>(attr);
    group.validate_metadata_overwrite(14, second, std::array{Write{base, 2 * page}});
    reject(14, second, whole, invalid);
}
}

int main() {
    binding();
    VideoBuffers buffers;
    VideoOut video;
    Memory memory;
    uint64_t missing{};
    auto apply = [&](Args a) {
        return buffers.register_buffers(memory, video, a.handle, a.set, a.start, a.buffers, a.count,
                                        a.attribute, a.category, a.option,
                                        [&](uint64_t address, uint64_t size) {
            return size == footprint && (address == first || address == second) && address != missing;
        });
    };
    auto reject = [&](Args args, std::string_view reason) {
        const auto before = memory.bytes;
        const auto prior = buffers.lookup(1);
        try {
            apply(args);
        } catch (const std::runtime_error& error) {
            check(reason == error.what(), "unexpected rejection");
            check(buffers.lookup(1) == prior && memory.bytes == before && !memory.writes,
                  "failed registration changed state");
            return;
        }
        throw std::runtime_error("accepted invalid registration");
    };
    reject({}, "invalid_video_port");
    check(video.open(255, 0, 0, 0) == 1, "port open");
    for (uint64_t handle : std::array<uint64_t, 3>{0, 2, 0x100000001})
        reject({.handle = handle}, "invalid_video_port");
    for (Args bad : {Args{.set = 1}, Args{.start = 1}, Args{.count = 1}, Args{.count = 3},
                     Args{.category = 1}, Args{.option = 1ULL << 32}})
        reject(bad, "unsupported_video_buffer_group");
    for (uint64_t pointer : std::array<uint64_t, 4>{0, 9, 104, UINT64_MAX - 7}) {
        reject({.buffers = pointer}, "video_buffers_unreadable");
        reject({.attribute = pointer}, "video_buffer_attribute_unreadable");
    }
    memory.denied = descriptors + 63;
    reject({}, "video_buffers_unreadable");
    memory.denied = attributes + 79;
    reject({}, "video_buffer_attribute_unreadable");
    memory.denied = 0;
    for (size_t i = 0; i < 80; ++i) {
        memory.bytes[attributes + i] ^= 1;
        reject({}, "unsupported_video_buffer_attribute");
        memory.bytes[attributes + i] ^= 1;
    }
    for (size_t slot = 0; slot < 2; ++slot) {
        const auto address = slot ? second : first;
        for (uint64_t bad : std::array<uint64_t, 3>{0, address + 1, UINT64_MAX - 65535}) {
            memory.address(slot, bad);
            reject({}, "unsupported_video_buffer");
        }
        memory.address(slot, address);
        for (size_t i = 8; i < 32; ++i) {
            auto& byte = memory.bytes[descriptors + 32 * slot + i];
            byte = 1;
            reject({}, "unsupported_video_buffer");
            byte = 0;
        }
        missing = address;
        reject({}, "video_buffer_unmapped");
        missing = 0;
    }
    memory.address(1, first);
    reject({}, "overlapping_video_buffers");
    memory.address(1, second - 65536);
    reject({}, "overlapping_video_buffers");

    // Adjacent allocations in reverse order must preserve guest slot order.
    memory.address(0, second);
    memory.address(1, first);
    const auto before = memory.bytes;
    check(apply({}) == 0 && !memory.writes && memory.bytes == before, "registration changed memory");
    const auto* group = buffers.lookup(1);
    check(group && group->handle == 1 && group->addresses == std::vector{second, first}, "wrong slots");
    check(!buffers.lookup(0) && !buffers.lookup(2) && !VideoBuffers{}.lookup(1), "group escaped port");
    // The partially filled right and bottom metadata blocks still need
    // complete pages. The tiled color footprint alone underestimates this.
    {
        auto compressed = *group;
        constexpr uint64_t metadata = second + footprint, bytes = 8 * 5 * 4096;
        compressed.metadata = {metadata, metadata + bytes};
        check(compressed.validate(VideoBuffers::Policy::scoped) == footprint &&
              compressed.metadata_size() == bytes, "wrong display metadata extent");
        compressed.metadata[1] -= 4096;
        bool overlap = false;
        try { compressed.validate(VideoBuffers::Policy::scoped); }
        catch (const std::runtime_error& e) {
            overlap = std::string_view(e.what()) == "overlapping_video_buffers";
        }
        check(overlap, "overlooked the last metadata page");
    }
    // Submit a full-size draw to slot zero of the actual, reverse-ordered group.
    auto capture = ordered_fixture::Frame{}.capture;
    auto table = std::ranges::find(capture.resources, 0x37000, &gpu::Resource::address);
    check(table != capture.resources.end(), "missing last draw context");
    for (size_t at = 0; at + 8 <= table->bytes.size(); at += 8) {
        gpu::Word reg{};
        std::memcpy(&reg, table->bytes.data() + at, 4);
        const auto value = reg == 0x318 ? gpu::Word(second >> 8) :
                           reg == 0x390 ? gpu::Word(second >> 40) :
                           reg == 0x3b0 ? (3839u << 14) | 2159u : 0;
        if (reg == 0x318 || reg == 0x390 || reg == 0x3b0)
            std::memcpy(table->bytes.data() + at + 4, &value, 4);
    }
    std::vector<gpu::Snapshot> snapshots;
    for (const auto& resource : capture.resources) snapshots.push_back({resource.address, resource.bytes});
    const auto frame = gpu::CommandReducer{}.reduce_frame({capture.commands.words, snapshots},
        capture.commands.address, gpu::FramePolicy::generic);
    const auto match = runtime::match_registered_attachment(frame, *group);
    check(frame.flip.buffer == 0 && match.surface.address == second &&
          match.surface.width == 3840 && match.surface.height == 2160, "wrong submitted attachment");

    auto ranged = *group;
    ranged.start = 13;
    ranged.addresses.insert(ranged.addresses.begin(), second + footprint);
    metadata_coverage(ranged);
    auto request = frame;
    request.flip.buffer = 14;
    request.rendering_wait = gpu::RenderingWaitRequest{0, 1, 15};
    check(runtime::match_registered_attachment(request, ranged).surface.address == second,
          "guest slot did not select its packed descriptor");
    for (auto bad : {12u, 16u, UINT32_MAX}) {
        request.rendering_wait->index = bad;
        try {
            (void)runtime::match_registered_attachment(request, ranged);
            throw std::runtime_error("accepted out-of-range rendering wait");
        } catch (const gpu::Error& error) {
            check(std::string_view(error.reason) == "submission_registration_slot_mismatch",
                  "wrong rendering wait rejection");
        }
    }

    VideoBuffers swapped_slots;
    Memory swapped_memory;
    check(swapped_slots.register_buffers(swapped_memory, video, 1, 0, 0,
              descriptors, 2, attributes, 0, 0, [](uint64_t, uint64_t) { return true; }) == 0,
          "failed to register swapped slots");
    bool rejected = false;
    try {
        (void)runtime::match_registered_attachment(frame, *swapped_slots.lookup(1));
    } catch (const gpu::Error& error) {
        rejected = std::string_view(error.reason) == "submission_registration_attachment_missing";
    }
    check(rejected, "swapped slots matched the submitted attachment");

    memory.bytes.fill(0xff);
    reject({}, "video_buffers_already_registered");
    check(group->addresses == std::vector{second, first} &&
          std::equal(group->attribute.begin(), group->attribute.end(), before.begin() + attributes),
          "descriptor lifetime");
}
