#pragma once
#include "../../experiments/gpu/capture_stream.hpp"
#include "../../experiments/gpu/offline_sync.hpp"
#include "../../experiments/gpu/offline_depth.hpp"
#include "../../experiments/live/scoped_graphics_user.hpp"
#include "runtime/agc_release.hpp"
#include "services/extra_driver.hpp"
#include "history_indexed.hpp"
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

// Once registered, a slot cannot silently change owners or double as
// synchronization storage.
struct DisplayPrefix {
    const OfflineDisplay* registration{};
    bool continuous{true};
    std::array<bool, video_slot_count> written{};
    std::set<Address> written_words;
    std::vector<BufferRange> sync_commands;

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

    void check_slots(BufferRange range, size_t at) const {
        for (size_t i = 0; i < registration->addresses.size(); ++i)
            DisplayUse{*registration, registration->start + Word(i)}.check_write(range.address, range.bytes, at);
    }

    // A complete pre-submit snapshot identifies storage, never availability.
    BufferRange wait_surface(const Packet& p, std::span<const Snapshot> memory) const {
        const auto slot = p.payload[1];
        if (p.payload[0] != registration->handle || !registration->contains(slot) || written[slot])
            throw Error{"unproven_rendering_wait", p.offset};
        const BufferRange surface{registration->address(slot), registration->allocation_size()};
        const auto it = std::ranges::find(memory, surface.address, &Snapshot::address);
        if (it == memory.end() || it->data.size() != surface.bytes)
            throw Error{"unproven_wait_surface", p.offset};
        return surface;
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
    display.sync_commands.push_back({commands.address, commands.words.size()*sizeof(Word)});
}

// Every packet after the flip must have its own sync event in parent order.
// Scratch lives in the command buffer. No registered surface, including a
// different slot on the same port, can also own a synchronization write.
inline void check_flip_events(const DisplayPrefix& display, std::span<const Packet> packets,
                              std::span<const OrderedEvent> events, size_t flip,
                              std::vector<BufferRange>* writes) {
    const auto start = std::ranges::upper_bound(packets, flip, {}, &Packet::offset);
    if (start == packets.end() || size_t(packets.end()-start) != events.size())
        throw Error{"incomplete_sync", flip};
    for (size_t i = 0; i < events.size(); ++i) {
        const auto* sync = std::get_if<SyncEvent>(&events[i]);
        if (!sync || sync->offset != start[i].offset) throw Error{"sync_order", start[i].offset};
        if (sync->kind != SyncOp::write_data && sync->kind != SyncOp::release_mem &&
            sync->kind != SyncOp::standalone_release) continue;
        display.check_slots({sync->address, sync->bytes}, sync->offset);
        if (writes && sync->kind == SyncOp::standalone_release)
            writes->push_back({sync->address, sync->bytes});
    }
}

// One retired depth/volume submission, immediately before the indexed
// submission. A suspension consumes a serial, not a submission.
// Keep whole extents, including stores with no snapshot of their destination.
struct MixedPrefix {
    std::vector<BufferRange> reserved;
    std::vector<Resource> resources;
    FlipRequest last_flip{};

    void finish(SubmissionCapture& capture, const DisplayPrefix& display, FlipRequest flip) {
        // All scratch writes are inside the protected parent. The wait proof
        // supplied the preceding stores and labels, the flip the final two.
        reserved.push_back({capture.commands.address, capture.commands.words.size()*sizeof(Word)});
        const auto programs = IndexedDrawProof::declarations(capture);
        for (auto range : reserved) {
            require(IndexedDrawProof::outside_programs(programs, range), "conflicting_mixed_history");
            display.check_slots(range, flip.offset);
            display.check_fresh(range.address, range.bytes, flip.offset);
        }
        // A declaration may extend beyond the available snapshot. Only
        // exact immutable owners can be compared byte for byte below.
        for (auto range : programs) {
            check_resource_range(range.address, range.bytes);
            display.check_slots(range, flip.offset);
            display.check_fresh(range.address, range.bytes, flip.offset);
            const auto it = std::ranges::find(capture.resources, range.address, &Resource::address);
            if (it == capture.resources.end() || it->bytes.size() != range.bytes)
                reserved.push_back(range);
        }
        // No other registered slot may double as a table or shader input.
        // Retirement of the queue entry says nothing about scan-out.
        const auto& port = *display.registration;
        for (const auto& r : capture.resources)
            if (r.address != port.address(flip.buffer))
                display.check_slots({r.address, r.bytes.size()}, flip.offset);
        reserved.push_back({port.address(flip.buffer), port.allocation_size()});
        last_flip = flip;
        resources = std::move(capture.resources);
    }

    void check_inputs(const DisplayPrefix& display, const WordBuffer& commands,
                      std::span<const Snapshot> memory, std::span<const BufferRange> programs) const {
        require(display.continuous && display.registration, "stale_display_registration");
        // extend() bounded every range to the 48-bit guest address space.
        auto fresh = [&](Address address, size_t bytes, std::span<const uint8_t> shared = {}) {
            display.check_fresh(address, bytes, 0);
            for (auto range : reserved)
                require(address >= range.address + range.bytes || range.address >= address + bytes,
                        "stale_mixed_history");
            for (const auto& r : resources) {
                if (address >= r.address + r.bytes.size() || r.address >= address + bytes) continue;
                require(address == r.address && std::ranges::equal(r.bytes, shared),
                        "conflicting_mixed_history");
            }
        };
        const size_t size = commands.words.size()*sizeof(Word);
        fresh(commands.address, size);
        display.check_slots({commands.address, size}, 0);
        require(IndexedDrawProof::outside_programs(programs, {commands.address, size}), "unproven_setup_owner");
        for (const auto& r : memory) fresh(r.address, r.data.size(), r.data);
        // No bytes are available to prove sharing for a declaration
        // without an exact snapshot. Check its full extent separately.
        for (auto range : programs) {
            const auto it = std::ranges::find(memory, range.address, &Snapshot::address);
            if (it != memory.end() && it->data.size() == range.bytes) continue;
            check_resource_range(range.address, range.bytes);
            display.check_slots(range, 0);
            fresh(range.address, range.bytes);
        }
    }
};

// Check the successor on the same reducer, at the original packet boundaries.
// No other queue or intervening submission can supply any of these owners.
struct AdjacentSetup {
    const MixedPrefix& prior;
    const DisplayPrefix& display;
    std::span<const Word> words;
    std::span<const Snapshot> memory;
    std::span<const Packet> packets;
    std::vector<BufferRange> programs;
    IndexedDrawProof::Owners owners{};
    std::optional<size_t> wait_index{};
    std::optional<size_t> call{};
    std::optional<FlipRequest> flipped{};
    std::map<Address, Word> reusable{};
    Address mask{};
    size_t draws{};

    void check_owner(const Packet& p) {
        const bool table = !p.pairs.empty();
        const auto w = p.payload;
        const Address base = table ? p.address : w[2] | (Address(w[3]) << 32);
        const size_t bytes = table ? p.pairs.size()*sizeof(Word) : 8;
        const auto it = std::ranges::find(memory, base, &Snapshot::address);
        if (!base || it == memory.end() || it->data.size() != bytes ||
            !IndexedDrawProof::outside_programs(programs, {base, bytes}))
            throw Error{"unproven_setup_owner", p.offset};
        if (!owners.emplace(base, IndexedDrawProof::Owner::exclusive).second) {
            // A second setup can reread the same immutable table in the
            // same bank. Never reopen a timestamp, attachment or mask.
            auto previous = reusable.find(base);
            if (!table || previous == reusable.end() || previous->second != p.opcode)
                throw Error{"unproven_setup_owner", p.offset};
            reusable.erase(previous);
        }
        display.check_slots({base, bytes}, p.offset);
        if (!table && (base % 8 || w[0] != 0x06000528 || w[1] != 0x60000000 || w[4] || w[5] || w[6] ||
                       std::ranges::find(prior.resources, base, &Resource::address) != prior.resources.end()))
            throw Error{"unproven_setup_release", p.offset};
    }

    void wait(size_t i, std::span<const OrderedEvent> events) {
        const auto& p = packets[i];
        auto release_at = [&](size_t event, size_t packet) {
            const auto* e = std::get_if<SyncEvent>(&events[event]);
            return e && e->kind == SyncOp::standalone_release && e->offset == packets[packet].offset;
        };
        // A user bank and CX restore each end with an owned timestamp.
        // A third timestamp must immediately follow the wait.
        if (i != 4 || words[packets[0].offset] != 0xc0107600 || words[packets[2].offset] != 0xc0039f00 ||
            events.size() != 2 || !release_at(0, 1) || !release_at(1, 3) || p.payload[2] ||
            i+1 == packets.size())
            throw Error{"unsupported_operation", p.offset};

        if (p.payload[0] != prior.last_flip.handle || p.payload[1] == prior.last_flip.buffer)
            throw Error{"unproven_rendering_wait", p.offset};
        display.wait_surface(p, memory);
        wait_index = i;
    }

    bool launch(const SubmissionCapture& submission, const CommandEvent& draw) try {
        if (draws == 2 || !wait_index || !draw.is_reduced_draw()) return false;
        const auto end = std::ranges::lower_bound(packets, draw.offset, {}, &Packet::offset);
        if (end == packets.end() || end->offset != draw.offset || end->opcode != 0x35) return false;
        const auto prefix = packets.first(end-packets.begin());
        const auto& port = *display.registration;
        const auto color = port.address(packets[*wait_index].payload[1]);
        IndexedDrawProof proof{submission, draw, memory, port, programs, owners};
        proof.setup(prefix);
        proof.bindings();
        const auto next_mask = proof.attachments(color, mask);
        // Both destinations have exact, disjoint snapshot owners. The
        // prefix check already excluded reserved writes and partial aliases.
        for (auto base : {color, next_mask}) {
            if (std::ranges::find(prior.resources, base, &Resource::address) != prior.resources.end())
                return false;
        }
        owners = std::move(proof.used);
        if (!draws) {
            owners.emplace(color, IndexedDrawProof::Owner::exclusive);
            mask = next_mask;
            for (const auto& p : prefix)
                if (!p.pairs.empty()) reusable.emplace(p.address, p.opcode);
        } else {
            reusable.clear();
        }
        ++draws;
        return true;
    } catch (const Error&) {
        return false;
    } catch (const std::runtime_error&) {
        return false;
    }

    // extend and check_inputs excluded partial aliases, prior writes and
    // command scratch. Every draw operand, setup table and timestamp has
    // an exact owner, so removing its base excludes the entire allocation.
    // Do not reinterpret a shared allocation from the retired submission.
    bool call_input(Snapshot r) const {
        if (!call || owners.contains(r.address) ||
            std::ranges::find(prior.resources, r.address, &Resource::address) != prior.resources.end() ||
            !IndexedDrawProof::outside_programs(programs, {r.address, r.data.size()})) return false;
        const auto& port = *display.registration;
        return std::ranges::none_of(port.addresses, [&](Address base) {
            return r.address < base ? base-r.address < r.data.size() : r.address-base < port.allocation_size();
        });
    }

    BufferRange flip(FlipRequest request) {
        const auto wait = packets[*wait_index].payload;
        if (request.handle != wait[0] || request.buffer != wait[1] || request.mode != 1)
            throw Error{"unsupported_operation", request.offset};
        flipped = request;
        const auto& port = *display.registration;
        return {port.address(request.buffer), port.allocation_size()};
    }

    void check(size_t i, std::span<const OrderedEvent> events) {
        const auto& p = packets[i];
        const auto header = words[p.offset];
        if (call) {
            // The shared call decoder verifies the complete triplet,
            // including the reset. Only the matching flip may follow it.
            if ((i == *call && header == 0xc0023f01) ||
                (i == *call+1 && header == 0xc0022000) ||
                (i == *call+2 && header == 0xc004105c)) return;
        } else if (!wait_index) {
            if (header == 0xc0021018) return wait(i, events);
            if (header == 0xc0107600 && p.payload[0] == 0x240) return;
            if (header == 0xc0039f00 || header == 0xc0064900) return check_owner(p);
        } else if (i == *wait_index+1) {
            if (header != 0xc0064900) throw Error{"invalid_wait_release", p.offset};
            return check_owner(p);
        } else if (i == *wait_index+2) {
            // The shared reducer consumes the entire scratch barrier or
            // rejects it. Its only writes are inside the protected parent.
            if (header == 0xc0004600 && p.payload[0] == 0x407) return;
        } else {
            if (draws == 2 && header == 0xc0022000 && p.payload[0] == 0x31100 &&
                packets[i-2].opcode == 0x35 && packets[i-1].opcode == 0x9f &&
                i+1 < packets.size() && words[packets[i+1].offset] == 0xc0023f01) {
                call = i+1;
                return;
            }
            // Only register and index setup can follow the barrier. UC
            // queue control tags are not ordinary register writes.
            if (!p.pairs.empty()) {
                check_owner(p);
                if (p.opcode == 0x64) {
                    for (size_t j = 0; j < p.pairs.size(); j += 2)
                        if (p.pairs[j] == 0x342) throw Error{"unsupported_register", p.offset};
                }
                return;
            }
            if (p.opcode == 0x76 || header == 0xc0002f00 || header == 0xc0012600 ||
                header == 0xc0001300 || header == 0xc0017a00 ||
                header == 0xc0033500 || header == 0xc0042700 || header == 0xc0012d00) return;
        }
        throw Error{"unsupported_operation", p.offset};
    }
};

// After both flips there is no proof of scan-out or of refreshed storage.
// Drop the bytes, but retain the complete union of the two submissions.
// Subsequent user-data restores need no reads from any of these owners.
struct RetiredGraphics {
    std::map<Address, Address> occupied;
    std::array<Word, 2> flipped_slots;

    RetiredGraphics(const MixedPrefix& mixed, const AdjacentSetup& setup, Address commands) {
        require(setup.flipped && setup.draws == 2 && setup.mask, "unproven_queue_history");
        flipped_slots = {mixed.last_flip.buffer, setup.flipped->buffer};
        auto keep = [&](BufferRange range) {
            check_resource_range(range.address, range.bytes);
            auto& end = occupied[range.address];
            end = std::max(end, range.address + range.bytes);
        };
        for (auto range : setup.display.sync_commands) keep(range);
        for (auto range : mixed.reserved) keep(range);
        for (const auto& r : mixed.resources) keep({r.address, r.bytes.size()});
        keep({commands, setup.words.size_bytes()});
        for (auto range : setup.programs) keep(range);
        // Both draw planes, all tables, predicates, children and external
        // releases have exact snapshot owners. Scratch is inside the parent.
        const auto color = setup.display.registration->address(setup.flipped->buffer);
        for (auto r : setup.memory) {
            if (r.address != color)
                setup.display.check_slots({r.address, r.data.size()}, setup.flipped->offset);
            keep({r.address, r.data.size()});
        }
        // Store extents can include smaller snapshots. Merge overlaps so
        // a later lookup cannot miss the tail of a longer allocation.
        for (auto it = occupied.begin(); it != occupied.end(); ) {
            auto next = std::next(it);
            if (next != occupied.end() && next->first < it->second) {
                it->second = std::max(it->second, next->second);
                occupied.erase(next);
            } else it = next;
        }
    }

    void claim(const DisplayPrefix& display, BufferRange range, size_t at) {
        // extend() checked the 48-bit limit and within-submission aliases.
        display.check_slots(range, at);
        display.check_fresh(range.address, range.bytes, at);
        auto it = occupied.lower_bound(range.address);
        const auto end = range.address + range.bytes;
        if ((it != occupied.end() && it->first < end) ||
            (it != occupied.begin() && std::prev(it)->second > range.address))
            throw Error{"stale_graphics_history", at};
        occupied.emplace_hint(it, range.address, end);
    }
};

// Both queues can publish two timestamps and an immediate qword. Only
// graphics can restore user banks or read a context table. Reserve every
// write across queues without making its pre-write snapshot readable again.
struct RetiredSetup {
    RetiredGraphics& prior;
    const DisplayPrefix& display;
    Submission input;
    std::span<const Packet> packets;
    std::span<const BufferRange> programs;
    bool graphics;
    bool context{};
    static constexpr Word banks[]{0x240, 0xc, 0x8c};
    static constexpr size_t tail_size = 3;

    size_t bank_count() const { return graphics ? std::size(banks) : 0; }

    void claim(BufferRange range, size_t at) {
        if (!range.address || !IndexedDrawProof::outside_programs(programs, range))
            throw Error{"unproven_setup_owner", at};
        prior.claim(display, range, at);
    }

    void owner(Address address, size_t bytes, size_t at) {
        const auto it = std::ranges::find(input.snapshots, address, &Snapshot::address);
        if (it == input.snapshots.end() || it->data.size() != bytes)
            throw Error{"unproven_setup_owner", at};
        claim({address, bytes}, at);
    }

    void check(size_t i) {
        const auto& p = packets[i];
        const auto words = input.words.subspan(p.offset, p.payload.size()+1);
        const auto w = p.payload;
        if (i < bank_count()) {
            if (!runtime::live_profile::scoped_queue_user_write(words) || w[0] != banks[i])
                throw Error{"unsupported_operation", p.offset};
            return;
        }
        const size_t index = i - bank_count();
        if (graphics && index == 1 && words.front() == 0xc0039f00) {
            // A CX restore between timestamps begins another graphics
            // setup. The reducer checks every register before the wait.
            context = true;
            return owner(p.address, p.pairs.size()*sizeof(Word), p.offset);
        }
        if (context && index == tail_size && words.front() == 0xc0021018 && !w[2]) {
            const auto surface = display.wait_surface(p, input.snapshots);
            if (!IndexedDrawProof::outside_programs(programs, surface))
                throw Error{"unproven_wait_surface", p.offset};
            // PS5GPU v1 records registrations and queue retirements, but no
            // scan-out completion for either flip on this registration before
            // the wait. A second flip or a timestamp cannot release the first.
            if (std::ranges::find(prior.flipped_slots, w[1]) != prior.flipped_slots.end())
                throw Error{"unproven_rendering_wait", p.offset};
            throw Error{"unsupported_operation", p.offset};
        }
        const Word control = index == 2 && !context ? 2u << 29 : 3u << 29;
        if (index >= tail_size || words.size() != 8 || !runtime::release::inline_release(words.data()) ||
            w[1] != control || w[4] || w[5])
            throw Error{"unsupported_operation", p.offset};
        const Address address = w[2] | (Address(w[3]) << 32);
        if (address % 8) throw Error{"unproven_setup_owner", p.offset};
        owner(address, 8, p.offset);
    }

    void finish(std::span<const OrderedEvent> events) const {
        if (context || packets.size() != bank_count() + tail_size || events.size() != tail_size)
            throw Error{"incomplete_sync", input.words.size()};
        require(input.snapshots.size() == tail_size, "unproven_setup_owner");
    }
};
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
        const auto entries = journal(directory);
        auto matches = [&](const Entry& e) { return e.queue == 1 && e.serial == requested.sequence; };
        CommandReducer reducer;
        std::optional<MixedPrefix> mixed;
        std::optional<RetiredGraphics> retired;
        DisplayPrefix display;
        for (size_t i = 0; i < entries.size(); ++i) {
            const auto& entry = entries[i];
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
            const bool prior = !matches(entry);
            if (!prior) require(bytes == target, "capture_target_mismatch");
            if (mixed) require(entry.queue == 1, "unproven_queue_history");
            // Captured queue IDs add one to the driver's zero-based index.
            if (retired && entry.queue != 1)
                require(entry.queue > services::compute_queue_begin && entry.queue <= services::compute_queue_end,
                        "unproven_queue_history");
            // Resolve the indexed draw against its own original frame.
            // Supplementary ranges provide storage, never registrations.
            const auto frame = mixed ? capture : SubmissionCapture{};
            const auto programs = retired ? IndexedDrawProof::declarations(capture) : std::vector<BufferRange>{};
            extend(ranges, capture);
            std::vector<Snapshot> memory;
            for (const auto& r : capture.resources) memory.push_back({r.address, r.bytes});
            const bool prefix = prior && !mixed && !retired;
            if (prefix) {
                try {
                    check_sync(capture, memory, entry.clocks, display);
                    continue;
                } catch (const offline::SyncDecodeError&) {
                    // The sync decoder consumes the whole buffer before
                    // check_sync records any effects. Never retry a bad owner.
                    if (entry.queue != 1 || i+1 == entries.size() || entries[i+1].queue != 1) throw;
                }
            }
            const auto& commands = capture.commands;
            Submission input{commands.words, memory};
            size_t clocks = 0;
            const auto packets = inspect(input);
            for (const auto& p : packets) {
                // Only the checked child supplies UC tables in this prefix.
                // A parent UC table could hide a queue control tag. Do not
                // inherit a table assembled across distinct allocations.
                if (prefix && !p.pairs.empty()) {
                    const auto owner = std::ranges::find(memory, p.address, &Snapshot::address);
                    if (p.opcode == 0x64 || !p.address || owner == memory.end() ||
                        owner->data.size() != p.pairs.size()*sizeof(Word))
                        throw Error{"unproven_queue_history", p.offset};
                }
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
            if (retired) {
                require(display.continuous && display.registration, "stale_display_registration");
                for (auto range : programs) check_resource_range(range.address, range.bytes);
                RetiredSetup setup{*retired, display, input, packets, programs, entry.queue == 1};
                setup.claim({commands.address, input.words.size_bytes()}, 0);
                // A release-only queue can neither read nor change graphics
                // registers. Both queues use the original packet boundaries.
                CommandReducer releases;
                (setup.graphics ? reducer : releases).reduce_impl(
                    input, commands.address, &events, nullptr, FramePolicy::generic, DrawSupport::mixed,
                    {}, {}, {}, {[&](size_t index, auto) { setup.check(index); }, {}, {}});
                setup.finish(events);
                if (!prior) return events;
                continue;
            }
            if (mixed) {
                AdjacentSetup setup{*mixed, display, input.words, memory, packets,
                                    IndexedDrawProof::declarations(frame)};
                mixed->check_inputs(display, commands, memory, setup.programs);
                size_t sync_start{};
                reducer.reduce_impl(input, commands.address, &events, nullptr, FramePolicy::generic,
                                    DrawSupport::mixed, {}, {}, [&](FlipRequest request) {
                    sync_start = events.size();
                    return setup.flip(request);
                }, {
                    [&](size_t index, auto preceding) { setup.check(index, preceding); },
                    [&](const CommandEvent& draw) { return setup.launch(frame, draw); },
                    [&](Snapshot r) { return setup.call_input(r); }
                });
                if (setup.flipped)
                    check_flip_events(display, packets, std::span(events).subspan(sync_start),
                                      setup.flipped->offset, nullptr);
                if (!prior) return events;
                retired.emplace(*mixed, setup, commands.address);
                mixed.reset();
                continue;
            }
            if (prior) mixed.emplace();
            std::optional<RenderingWaitRequest> waited;
            std::optional<FlipRequest> flipped;
            size_t sync_start{};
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
                    if (prior) mixed->reserved.assign(writes.begin(), writes.end());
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
                check_flip_events(display, packets, std::span(events).subspan(sync_start),
                                  flipped->offset, prior ? &mixed->reserved : nullptr);
            if (!prior) return events;
            require(flipped.has_value(), "unproven_queue_history");
            mixed->finish(capture, display, *flipped);
        }
        throw Error{"missing_capture_target", 0};
    }
};
} // namespace ps5::gpu
