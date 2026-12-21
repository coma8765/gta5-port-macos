#pragma once
#include "offline_probe.hpp"
#include "offline_fill.hpp"
#include "offline_depth.hpp"
#include "gpu/guest_surface_write.hpp"
#include "offline_display.hpp"
#include "offline_upload.hpp"

#include <algorithm>
#include <cstring>

namespace ps5::gpu::offline {
inline Resource compute_kernel(const SubmissionCapture& capture, const CommandEvent& cmd) {
    // Resource configuration selects the decoder, never authorizes execution.
    // Each decoder checks the registered program, grid and descriptors.
    switch (cmd.require(0x2e12)) {
    case 0x402c0081: return offline_clear(capture, cmd);
    case 0x402c0040: case 0x402c0080: return offline_fill_metal(capture, cmd);
    case 0x402c00c1: return offline_upload_metal(capture, cmd);
    default: throw Error{"unsupported_compute_layout", cmd.offset};
    }
}

inline bool compute_stream(std::span<const Word> words) {
    size_t at = 0;
    while (words.size()-at >= 8 && words[at] == 0xc0064900) at += 8;
    if (at >= words.size() || !setter(words[at])) return false;
    // Preserve the established indexed-dispatch path for unframed workloads.
    return at != 0;
}

// A transaction owns a mutable copy of the recorded inputs. Earlier writes
// become visible to tables, shaders and predicates in packet order. Only a
// fully successful transaction can publish writes into another submission.
struct ComputeStream {
    SubmissionCapture capture;
    std::span<const uint64_t> ticks;
    size_t samples{}, dispatches{}, barriers{}, unavailable{}, branches{}, skipped{};
    std::vector<Resource> writes;
    size_t remaining = 128u << 20;
    CommandReducer registers{};
    bool clean_graphics{};
    const OfflineDisplay* display{};
    const DisplayUse* active{};
    std::optional<Word> instances, waiting, flip;
    std::optional<bool> zero_backing;
    std::vector<uint8_t> display_pixels;

    ComputeStream(SubmissionCapture input, std::span<const uint64_t> clocks,
                  bool clean = false, const OfflineDisplay* video = nullptr)
        : capture(std::move(input)), ticks(clocks), clean_graphics(clean), display(video) {}

    std::span<const uint8_t> read(Address address, size_t bytes) const {
        std::vector<Snapshot> snapshots;
        for (const auto& r : capture.resources) snapshots.push_back({r.address, r.bytes});
        return resource_range(address, bytes, snapshots);
    }

    void check_write(Address address, size_t size, size_t at) const {
        if (active) active->check_write(address, size, at);
        if (flip) DisplayUse{*display, *flip}.check_write(address, size, at);
    }

    void apply(Resource result, size_t at) {
        const auto size = result.bytes.size();
        if (!size || size > remaining || writes.size() >= 4096)
            throw Error{"offline_write_limit", at, result.address, size, "resource"};
        check_write(result.address, size, at);
        remaining -= size;
        for (auto& r : capture.resources) {
            if (result.address < r.address || r.bytes.size() < size ||
                result.address-r.address > r.bytes.size()-size) continue;
            std::memcpy(r.bytes.data()+(result.address-r.address), result.bytes.data(), size);
            writes.push_back(std::move(result));
            return;
        }
        throw Error{"missing_write_backing", at, result.address, size, "resource"};
    }

    // Samples are never reconstructed from a host clock. A diagnostic may
    // continue without a timestamp only by withdrawing the complete backing
    // range. Later consumers then fail instead of seeing a stale label.
    void release(const SyncStep& step, size_t at, bool diagnostic) {
        if (!step.address) return;
        read(step.address, 8);
        if (step.timestamp && samples == ticks.size()) {
            if (!diagnostic) throw Error{"missing_release_timestamp", at, step.address, 8, "sync"};
            std::erase_if(capture.resources, [&](const Resource& r) {
                return r.address <= step.address && step.address-r.address < r.bytes.size();
            });
            ++unavailable;
            return;
        }
        const auto value = step.timestamp ? ticks[samples++] : step.value;
        Resource result{step.address, std::vector<uint8_t>(8)};
        std::memcpy(result.bytes.data(), &value, 8);
        apply(std::move(result), at);
    }

    static std::pair<Address,Word> scratch_effect(std::span<const Word> words, size_t at, Address base) {
        const auto steps = decode_scoped_sync(words, base);
        if (steps.size() != 9 || steps[4].kind != SyncStep::nop || steps[5].kind != SyncStep::dma ||
            steps[6].kind != SyncStep::release || steps[7].kind != SyncStep::wait ||
            steps[8].kind != SyncStep::acquire)
            throw Error{"invalid_compute_barrier", at, 0, 0, "sync"};
        const auto address = steps[5].address;
        if (address < base+36 || address >= base+72 || steps[6].address != address ||
            steps[7].address != address)
            throw Error{"invalid_scratch_target", at, address, 4, "resource"};
        const Word value = steps[6].value;
        if ((value & steps[7].mask) != steps[7].value)
            throw Error{"unsatisfied_wait", at+steps[7].offset, address, 4, "sync"};
        return {address, value};
    }

    void scratch(std::span<const Word> words, size_t at) {
        auto [address,value] = scratch_effect(words, at, capture.commands.address+at*4);
        check_write(address, 4, at);
        Resource label{address, std::vector<uint8_t>(4)};
        std::memcpy(label.bytes.data(), &value, 4);
        writes.push_back(std::move(label));
        ++barriers;
    }

    // Pinned AnyPS5 Pm4::PredicationPasses reads the value after outstanding
    // writes. Only the explicit 64-bit set / conditional IB / reset group.
    struct PredicatedCall { Address predicate, target; size_t count; };
    static PredicatedCall decode_call(std::span<const Word> w, size_t at) {
        if (w.size() < 12 || w[1] != 0x31100 || w[4] != 0xc0023f01 ||
            (w[7] & 0xfff00000) != 0x0f200000 || w[8] != 0xc0022000 ||
            w[9] != 0x1100 || w[10] || w[11])
            throw Error{"unsupported_predication", at, 0, 0, "packet", w[0]};
        const auto predicate = w[2] | (Address(w[3]) << 32);
        const auto target = w[5] | (Address(w[6]) << 32);
        const size_t count = w[7] & 0xfffff;
        if (!predicate || predicate%16 || !target || target%4 || !count || count > max_submission_words ||
            target > (Address{1} << 48) - count*4)
            throw Error{"invalid_predication_range", at, target, count*4, "resource"};
        return {predicate, target, count};
    }
    void conditional(std::span<const Word> w, size_t at) {
        auto [predicate,target,count] = decode_call(w, at);
        const auto bytes = read(predicate, 8);
        ++branches;
        if (std::ranges::all_of(bytes, [](auto v){ return !v; })) {
            ++skipped;
            return;
        }
        const auto child = read(target, count*4);
        std::vector<Word> code(count);
        std::memcpy(code.data(), child.data(), child.size());
        const CommandEvent state{CommandKind::draw, at, 0, registers.register_state()};
        const bool no_ps = clean_graphics && capture.queue_id == 1 &&
                           !state.get(0x2c08) && !state.get(0x2c09);
        try {
            for (auto& r : offline_depth(capture, code, no_ps)) apply(std::move(r), at);
            // Context pop restores only CX. The validated SH, UC and
            // NUM_INSTANCES setters remain visible in the parent stream.
            std::vector<Snapshot> memory;
            for (const auto& r : capture.resources) memory.push_back({r.address, r.bytes});
            for (size_t pos = 0; pos < count;) {
                const auto n = packet_size(code, pos);
                if (code[pos] == 0xc0036300 || code[pos] == 0xc0036400)
                    registers.reduce({std::span(code).subspan(pos,n), memory});
                if (code[pos] == 0xc0002f00) instances = code[pos+1];
                pos += n;
            }
        } catch (Error& e) {
            e.word_address = target + e.offset*4;
            e.stage = "indirect";
            throw;
        }
    }

    // AnyPS5 VideoOutDriver.cpp captures reuse tickets per registered slot.
    // Only a free slot in the same registration is provable in this model.
    // A flip reads actual display memory, without implying a shader producer.
    void video(std::span<const Word> w, size_t at, bool diagnostic) {
        if (!clean_graphics || capture.queue_id != 1 || !display || w[1] != display->handle ||
            w[2] >= display->addresses.size() || flip)
            throw Error{"unproven_display_state", at, 0, 0, "registration"};
        display->validate();
        if (active && w[2] == active->slot)
            throw Error{"active_display_slot", at, display->addresses[w[2]], 0, "registration"};
        if (w[0] == 0xc0021018) {
            if (waiting || w[3]) throw Error{"invalid_rendering_wait", at};
            waiting = w[2];
            return;
        }
        if (!waiting || *waiting != w[2] || w[3] != 1) throw Error{"unmatched_flip", at};
        const auto surface = display->addresses[w[2]];
        const auto pitch = display->pitch ? display->pitch : display->width;
        const auto bytes = display->allocation_size();
        const auto backing = read(surface, bytes);
        zero_backing = std::ranges::all_of(backing, [](auto v){ return !v; });
        if (!diagnostic) {
            const auto width = display->width, height = display->height;
            display_pixels.resize(size_t(width)*height*4);
            const auto tile = rgba_tiles(surface, width, height);
            for (Word y = 0; y < height; ++y) {
                for (Word x = 0; x < width; ++x) {
                    const auto offset = display->mode ? (size_t(y)*pitch+x)*4 : guest_surface_offset(tile,x,y);
                    auto* dst = display_pixels.data()+(size_t(y)*width+x)*4;
                    std::memcpy(dst, backing.data()+offset, 4);
                    if (!display->format) std::swap(dst[0],dst[2]);
                }
            }
        }
        flip = w[2];
        waiting.reset();
    }

    void run(bool diagnostic) {
        const std::span<const Word> words = capture.commands.words;
        size_t setter_runs{}, table_pairs{};
        for (size_t at = 0; at < words.size();) {
            auto w = words.subspan(at);
            packet_size(words, at);
            if (setter(w[0])) {
                const auto start = at;
                if (++setter_runs > 4096) throw Error{"compute_setup_limit", at};
                do {
                    const auto n = packet_size(words, at);
                    if (n == 5 && words[at] != 0xc0037600) {
                        table_pairs += words[at+4];
                        if (table_pairs > 32768) throw Error{"table_limit", at};
                    }
                    at += n;
                } while (at < words.size() && setter(words[at]));
                load_setters(registers, capture, start, at);
                continue;
            }
            try {
                if (w[0] == 0xc0031500) {
                    if (dispatches >= 256) throw Error{"compute_dispatch_limit", at};
                    apply(compute_kernel(capture, direct_dispatch(registers, words, at)), at);
                    ++dispatches;
                    at += 5;
                } else if (compute_acquire(w)) {
                    ++barriers;
                    at += 10;
                } else if (w[0] == 0xc0004600 && w.size() >= 55) {
                    scratch(w.first(55), at);
                    at += 55;
                } else if (w[0] == 0xc0064900) {
                    const auto step = decode_scoped_sync(w.first(8)).front();
                    if (step.interrupt && w.size() != 8) throw Error{"early_interrupt", at};
                    release(step, at, diagnostic);
                    at += 8;
                } else if (w[0] == 0xc0021018 || w[0] == 0xc004105c) {
                    video(w, at, diagnostic);
                    at += packet_size(words, at);
                } else if (w[0] == 0xc0022000) {
                    conditional(w, at);
                    at += 12;
                } else throw Error{"unsupported_compute_packet", at, 0, 0, "packet", w[0]};
            } catch (const SyncDecodeError& e) {
                const auto pos = at+e.offset;
                throw Error{"unsupported_sync_packet", pos, 0, 0, "packet", pos < words.size() ? words[pos] : 0};
            }
        }
        if (waiting) throw Error{"missing_flip", words.size()};
        if (!dispatches) throw Error{"missing_dispatch", 0};
        if (samples != ticks.size()) throw Error{"extra_release_timestamp", 0, 0, 0, "sync"};
    }
};
}
