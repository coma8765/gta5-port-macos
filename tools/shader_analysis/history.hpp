#pragma once
#include "../../experiments/gpu/capture_stream.hpp"
#include "../../experiments/gpu/offline_sync.hpp"
#include "../../experiments/gpu/offline_depth.hpp"
#include <charconv>
#include <fstream>
#include <set>

namespace ps5::gpu {
namespace history {
// Restricted reader for the private journal and range formats in
// offline_stream.cpp. Only complete streams starting at serial one qualify.
using namespace stream;
using Bytes = std::vector<uint8_t>;

inline Bytes read_file(const fs::path& path, size_t limit) {
    require(fs::is_regular_file(fs::symlink_status(path)), "missing_capture_file");
    const auto size = fs::file_size(path);
    require(size && size <= limit, "invalid_capture_file_size");
    std::ifstream input(path, std::ios::binary);
    Bytes bytes(size);
    require(input.read(reinterpret_cast<char*>(bytes.data()), bytes.size()) &&
            input.peek() == std::char_traits<char>::eof(), "capture_read_failed");
    return bytes;
}

struct Entry {
    fs::path file;
    Word queue{}, serial{}, checksum{}, ranges{};
    bool retired{};
    std::optional<OfflineDisplay> display;
    size_t clocks{};
};

inline std::vector<Entry> journal(const fs::path& directory) {
    auto bytes = read_file(directory / index_name, max_journal);
    std::string_view data(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    require(data.starts_with("PS5GPU 1\n"), "invalid_capture_version");
    data.remove_prefix(9);

    std::set<Word> started;
    Order order;
    std::vector<Entry> entries;
    bool pending = false;
    while (!data.empty()) {
        const auto start = bytes.size() - data.size();
        auto n = data.find('\n');
        require(n <= 128 + video_slot_count * 21, "truncated_capture_record");
        auto line = data.substr(0, n);
        require(!line.empty() && line.back() != ' ', "invalid_capture_record");
        data.remove_prefix(n + 1);
        auto field = [&] {
            auto cut = line.find(' ');
            auto value = line.substr(0, cut);
            line = cut == line.npos ? std::string_view{} : line.substr(cut + 1);
            return value;
        };
        auto number = [&]<class T = uint32_t>(T value = {}) {
            auto token = field();
            require(!token.empty(), "missing_capture_field");
            const auto end = token.data() + token.size();
            auto result = std::from_chars(token.data(), end, value);
            require(result.ec == std::errc{} && result.ptr == end, "invalid_capture_field");
            return value;
        };
        auto kind = field();
        if (kind == "submit") {
            require(!pending && entries.size() < max_events && number() == entries.size()+1,
                    "invalid_capture_order");
            auto& item = entries.emplace_back();
            item.file = directory / std::to_string(entries.size()) / "frame.ps5s";
            item.queue = number();
            item.serial = number();
            require(!started.insert(item.queue).second || item.serial == 1, "missing_queue_prefix");
            order.observe(item.queue, item.serial);
            item.checksum = number();
            item.ranges = number();
            pending = true;
        } else if (kind == "suspend") {
            require(!pending, "suspend_before_retirement");
            auto queue = number();
            require(queue == 1 && started.contains(queue), "invalid_suspension");
            order.observe(queue, number());
        } else if (kind == "display" || kind == "display_range") {
            require(pending && !entries.back().display && !entries.back().clocks,
                    "unexpected_display_registration");
            auto& display = entries.back().display.emplace();
            display.handle = number();
            display.width = number();
            display.height = number();
            Word count = 2;
            if (kind == "display_range") {
                display.start = number();
                count = number();
                require(valid_video_range(display.start, count), "invalid_display_registration");
            }
            display.addresses.resize(count);
            for (auto& address : display.addresses) address = number(uint64_t{});
            display.mode = number();
            display.pitch = number();
            display.format = number();
            display.validate();
        } else if (kind == "clock") {
            require(pending && entries.back().clocks < max_submission_words, "invalid_capture_clock");
            number(uint64_t{});
            ++entries.back().clocks;
        } else if (kind == "retire") {
            require(pending && number() == entries.size(), "invalid_capture_retirement");
            entries.back().retired = true;
            pending = false;
        } else if (kind == "end") {
            require(number() == entries.size() && number() == checksum(std::span(bytes).first(start)) &&
                    line.empty() && data.empty(), "capture_index_mismatch");
            require(!pending, "unretired_submission");
            return entries;
        } else throw Error{"unknown_capture_record", start};
        require(line.empty(), "trailing_capture_field");
    }
    throw Error{"unfinished_capture", bytes.size()};
}

inline void extend(std::span<const uint8_t> data, SubmissionCapture& capture) {
    auto next = [&] {
        require(data.size() >= 8, "truncated_capture_range");
        uint64_t n{};
        for (int i = 0; i < 8; ++i) n |= uint64_t(data[i]) << (8*i);
        data = data.subspan(8);
        return n;
    };
    const auto count = next(), missing = next();
    require(count <= max_ranges && !missing, "incomplete_capture_ranges");
    std::map<Address, Address> occupied;
    auto insert = [&](Address start, size_t size) {
        if (!size) return;
        check_resource_range(start, size);
        auto end = start + (size-1);
        auto it = occupied.lower_bound(start);
        require((it == occupied.end() || it->first > end) &&
                (it == occupied.begin() || std::prev(it)->second < start), "overlapping_capture_ranges");
        occupied.emplace(start, end);
    };
    for (auto* b : {&capture.commands, &capture.vertex, &capture.fragment})
        insert(b->address, b->words.size()*4);
    for (auto& b : capture.resources) insert(b.address, b.bytes.size());
    size_t remaining = max_payload;
    for (size_t i = 0; i < count; ++i) {
        auto base = next(), size = next();
        require(size && size <= remaining && size <= data.size(), "invalid_capture_range");
        insert(base, size);
        capture.resources.push_back({base, Bytes(data.begin(), data.begin()+size)});
        data = data.subspan(size);
        remaining -= size;
    }
    require(data.empty(), "trailing_capture_range");
}

// This prefix accepts sync and blank packets only. Once registered, a
// slot cannot silently change owners or double as synchronization storage.
struct DisplayPrefix {
    const OfflineDisplay* registration{};
    bool continuous{true};
    std::array<bool, video_slot_count> written{};
    std::set<Address> written_words;

    void observe(const Entry& entry) {
        if (registration && entry.display != *registration) continuous = false;
        if (entry.display) registration = &*entry.display;
    }

    void write(Address address, size_t bytes) {
        // The scratch release writes the same dword as the DMA. External
        // releases write two dwords, even before any display registration.
        if (written_words.size() <= max_events) {
            for (size_t i = 0; i < bytes; i += sizeof(Word))
                written_words.insert(address+i);
        }
        if (!registration || !continuous) return;
        const auto extent = registration->allocation_size();
        for (size_t i = 0; i < registration->addresses.size(); ++i) {
            const auto base = registration->addresses[i];
            if (address < base ? base-address < bytes : address-base < extent)
                written[registration->start+i] = true;
        }
    }

    void check_fresh(Address address, size_t bytes, size_t at) const {
        if (written_words.size() > max_events) throw Error{"capture_write_limit", at};
        const auto it = written_words.lower_bound(address > 3 ? address-3 : 0);
        if (it != written_words.end() && (*it < address || *it-address < bytes))
            throw Error{"stale_call_history", at};
    }
};

inline void check_sync(const SubmissionCapture& capture, std::span<const Snapshot> memory, size_t clocks,
                       DisplayPrefix& display) {
    using enum offline::SyncStep::Kind;
    const auto& commands = capture.commands;
    Address scratch{};
    size_t capacity{}, samples{};
    for (const auto& step : offline::decode_scoped_sync(commands.words, commands.address)) {
        switch (step.kind) {
        case blank_flip:
            require(capture.queue_id == 1, "invalid_blank_queue");
            if (!display.registration || display.registration->handle != step.value)
                display.continuous = false;
            break;
        case nop:
            scratch = commands.address + (step.offset + 1) * sizeof(Word);
            capacity = (step.length - 1) * sizeof(Word);
            break;
        case dma:
            display.write(step.address, 4);
            require(step.address >= scratch && step.address - scratch < capacity, "invalid_scratch_target");
            break;
        case wait:
            // The decoder requires the preceding scratch release of one to this label.
            require((1 & step.mask) == step.value, "unsatisfied_wait");
            break;
        case release:
            if (step.mask != UINT32_MAX && step.address) {
                resource_range(step.address, 8, memory);
                display.write(step.address, 8);
                samples += step.timestamp;
            }
            break;
        case acquire: case event: break;
        }
    }
    require(samples == clocks, "capture_clock_mismatch");
}

// Every packet after the flip must have its own sync event in parent order.
// Scratch lives in the command buffer. No registered surface, including a
// different slot on the same port, can also own a synchronization write.
inline void check_flip_events(const OfflineDisplay& display, std::span<const Packet> packets,
                              std::span<const OrderedEvent> events, size_t flip) {
    const auto start = std::ranges::upper_bound(packets, flip, {}, &Packet::offset);
    if (start == packets.end() || size_t(packets.end()-start) != events.size())
        throw Error{"incomplete_sync", flip};
    for (size_t i = 0; i < events.size(); ++i) {
        const auto* sync = std::get_if<SyncEvent>(&events[i]);
        if (!sync || sync->offset != start[i].offset) throw Error{"sync_order", start[i].offset};
        if (sync->kind != SyncOp::write_data && sync->kind != SyncOp::release_mem &&
            sync->kind != SyncOp::standalone_release) continue;
        for (size_t j = 0; j < display.addresses.size(); ++j)
            DisplayUse{display, display.start + Word(j)}.check_write(sync->address, sync->bytes, sync->offset);
    }
}
} // namespace history

// Keep the proof local to one fresh reducer. No reusable permission or
// independently supplied command span can escape the checked journal.
class OfflineHistory {
public:
    static std::vector<OrderedEvent> reduce(const std::filesystem::path& directory,
                                             const std::vector<uint8_t>& target) {
        using namespace history;
        const auto requested = decode_submission(target);
        require(requested.queue_id == 1, "invalid_graphics_queue");
        DisplayPrefix display;
        for (const auto& entry : journal(directory)) {
            display.observe(entry);
            require(entry.retired && !fs::is_symlink(entry.file.parent_path()), "invalid_capture_entry");
            auto bytes = read_file(entry.file, max_submission_bytes);
            require(submission_checksum(bytes) == entry.checksum, "capture_submission_checksum");
            auto capture = decode_submission(bytes);
            require(capture.queue_id == entry.queue && capture.sequence == entry.serial &&
                    capture.origin == requested.origin, "capture_position_mismatch");
            require(capture.vertex.words.empty() && capture.fragment.words.empty(), "unproven_shader_inputs");
            auto ranges = read_file(entry.file.parent_path() / "ranges.bin", range_limit);
            require(checksum(ranges) == entry.ranges, "capture_resource_checksum");
            extend(ranges, capture);
            std::vector<Snapshot> memory;
            for (const auto& r : capture.resources) memory.push_back({r.address, r.bytes});
            if (entry.queue != 1 || entry.serial != requested.sequence) {
                check_sync(capture, memory, entry.clocks, display);
                continue;
            }
            require(bytes == target, "capture_target_mismatch");
            const auto& commands = capture.commands;
            Submission input{commands.words, memory};
            size_t clocks = 0;
            const auto packets = inspect(input);
            for (const auto& p : packets) {
                if (commands.words[p.offset] != 0xc0064900) continue;
                const auto select = p.payload[1] >> 29;
                // The reducer checks scratch dwords against their NOP.
                if (select != 2 && select != 3) continue;
                const Address address = p.payload[2] | (Address(p.payload[3]) << 32);
                if (address) {
                    try {
                        resource_range(address, 8, memory);
                    } catch (Error& e) {
                        e.offset = p.offset;
                        throw;
                    }
                    clocks += select == 3;
                }
            }
            require(clocks == entry.clocks, "target_clock_mismatch");
            std::vector<OrderedEvent> events;
            std::optional<RenderingWaitRequest> waited;
            std::optional<FlipRequest> flipped;
            size_t sync_start{};
            CommandReducer reducer;
            reducer.reduce_impl(input, commands.address, &events, nullptr, FramePolicy::generic,
                                DrawSupport::mixed, [&](std::span<const Word> child) {
                require(offline_depth(capture, child, true).empty(), "unrepresented_depth_writes");
            }, [&](RenderingWaitRequest request, std::span<const BufferRange> writes) {
                // Never inherit a missing registration or assume scan-out completed.
                if (!display.continuous || !entry.display || entry.display->handle != request.handle ||
                    !entry.display->contains(request.index) || display.written[request.index])
                    throw Error{"unproven_rendering_wait", request.offset};
                DisplayUse slot{*entry.display, request.index};
                slot.check_write(commands.address, commands.words.size()*sizeof(Word), request.offset);
                for (auto range : writes) slot.check_write(range.address, range.bytes, request.offset);

                // Only a directly adjacent release, setup and IB can
                // reopen the snapshot after the wait. Keep the entire
                // view disjoint from previous queues' synchronization.
                const auto pos = std::ranges::find(packets, request.offset, &Packet::offset);
                if (packets.end()-pos >= 4 && commands.words[pos[2].offset] == 0xc0022000 &&
                    commands.words[pos[3].offset] == 0xc0023f01) {
                    display.check_fresh(commands.address, input.words.size_bytes(), pos[3].offset);
                    for (const auto& r : memory) display.check_fresh(r.address, r.data.size(), pos[3].offset);
                    waited = request;
                }
            }, [&](FlipRequest request) -> BufferRange {
                // The registration is immutable within this submission. The
                // argument is opaque VideoOut data, never an address to read.
                if (flipped || !waited || request.offset <= waited->offset || request.mode != 1 ||
                    request.handle != waited->handle || request.buffer != waited->index)
                    throw Error{"unsupported_operation", request.offset};
                flipped = request;
                sync_start = events.size();
                return {entry.display->address(request.buffer), entry.display->allocation_size()};
            });
            if (flipped)
                check_flip_events(*entry.display, packets, std::span(events).subspan(sync_start), flipped->offset);
            return events;
        }
        throw Error{"missing_capture_target", 0};
    }
};
} // namespace ps5::gpu
