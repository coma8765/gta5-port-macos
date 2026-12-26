#pragma once

#include "gpu/indexed_limits.hpp"
#include "gpu/submission.hpp"
#include "../gpu/volume_clear.hpp"
#include "services/scoped_map.hpp"
#include "services/scoped_vm.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <iterator>
#include <map>
#include <span>
#include <stdexcept>
#include <vector>

namespace ps5::runtime::live_profile {
// Count final destinations, independently of snapshot reads and intermediate
// GPU versions. A single range retains the existing 128 MiB ceiling.
struct ScopedComputeBudget {
    static constexpr size_t limit = 256u << 20;
    static constexpr size_t geometry_extra = 128u << 20;
    size_t used{}, extra_used{};
    // A synchronized presentation submission can combine storage images,
    // postprocessing and depth planes. Only its final unique outputs enter
    // the rollback journal. The display attachment has a separate cap.
    size_t ordinary_limit = limit;
    size_t extra_limit = geometry_extra;
    static constexpr ScopedComputeBudget postprocess() {
        return {0,0,5 * gpu::indexed_range_payload_limit,0};
    }

    constexpr bool charge(size_t bytes, bool geometry = false) {
        // Only verified geometry destinations may draw on the extra allowance.
        const auto extra = geometry ? std::min(bytes,extra_limit-extra_used) : 0;
        if (!bytes || bytes > gpu::indexed_range_payload_limit || bytes-extra > ordinary_limit-(used-extra_used))
            return false;
        extra_used += extra;
        used += bytes;
        return true;
    }
};

enum class ScopedGeometryPlane { none, color, keys, depth, stencil, htile };

// One paused submission, one publication attempt. CPU copies only. No guest
// code may run between decoding, snapshot collection and publication.
class ScopedWriteSet {
    struct Write {
        uint64_t address;
        size_t offset, size;
    };
    cpu::Engine& engine;
    const services::ScopedMap& mappings;
    const services::ScopedVm* reservations;
    gpu::WordBuffer commands;
    std::vector<gpu::BufferRange> immutable;
    std::vector<gpu::BufferRange> split_offscreen;
    std::vector<Write> writes;
    std::vector<uint8_t> original, pending;
    std::map<uint64_t, size_t> spans;
    std::vector<bool> scratch_nops;
    bool closed{};
    size_t attachment_bytes{}, dense_bytes{}, mip_bytes{}, volume_bytes{};
    ScopedComputeBudget compute;

    static bool overlaps(uint64_t a, size_t n, uint64_t b, size_t m) {
        return n && m && (a >= b ? a - b < m : b - a < n);
    }
    size_t command_bytes() const { return commands.words.size() * sizeof(uint32_t); }

    void check_target(uint64_t address, size_t n) const {
        if (!address || !n || address > UINT64_MAX - n || !mappings.owns_virtual(address, n) ||
            !engine.gpu_readable(address, n) || !engine.gpu_writable(address, n))
            throw std::runtime_error("invalid_scoped_write_target");
    }

    // Complete color planes may span adjacent mappings only at 64 KiB
    // tile boundaries in one reservation. DCC key pages stay in a single
    // mapping. This check does not grant write authority.
    size_t offscreen_chunk(uint64_t address, size_t n, size_t limit = 4u << 20) {
        constexpr size_t tile = 65536, key_page = 4096;
        const bool keys = n <= 4 * key_page && !(n % key_page) && !(address % key_page);
        if (!address || !n || n > limit || address > UINT64_MAX - n ||
            (!keys && (address % tile || n % tile)))
            throw std::runtime_error("invalid_scoped_offscreen_extent");
        if (mappings.owns_virtual(address, n)) return n;
        if (keys || !reservations || !reservations->contains(address, n) ||
            !mappings.covers_virtual(address, n))
            throw std::runtime_error("unowned_scoped_offscreen");
        split_offscreen.push_back({address, n});
        return tile;
    }

    // Only a real packet boundary authorizes the fixed scratch NOP. A NOP
    // tag embedded in another packet's payload must not grant write access.
    void check_scratch(size_t offset, uint64_t address, size_t consumed) {
        // A validated transfer discards the suffix. Still protect and
        // re-read the complete allocation at commit.
        if (consumed == std::dynamic_extent) consumed = commands.words.size();
        if (!consumed || consumed > commands.words.size() ||
            (!scratch_nops.empty() && scratch_nops.size() != consumed))
            throw std::runtime_error("invalid_scoped_packet");
        const auto words = std::span(commands.words).first(consumed);
        if (scratch_nops.empty()) {
            scratch_nops.resize(words.size());
            for (size_t i = 0; i < words.size();) {
                const auto h = words[i];
                if (h == 0xffff1000u || h >> 30 == 2) {
                    ++i;
                    continue;
                }
                const size_t count = 2 + ((h >> 16) & 0x3fffu);
                if (h >> 30 != 3 || count > words.size() - i)
                    throw std::runtime_error("invalid_scoped_packet");
                scratch_nops[i] = h == 0xc0081000u;
                i += count;
            }
        }
        if (offset >= words.size() || !scratch_nops[offset] || address < commands.address ||
            address % 4 || (address - commands.address) / 4 <= offset ||
            (address - commands.address) / 4 >= offset + 10)
            throw std::runtime_error("invalid_scoped_scratch_target");
    }

    void begin() {
        if (closed) throw std::runtime_error("closed_scoped_write_set");
        closed = true; // A failed stage invalidates the entire plan.
    }
    void append(uint64_t address, std::span<const uint8_t> data, bool scratch, bool dense = false) {
        const auto n = data.size();
        if (n > gpu::max_submission_bytes + attachment_bytes + dense_bytes + mip_bytes + volume_bytes + compute.used - pending.size())
            throw std::runtime_error("scoped_write_budget");
        check_target(address, n);
        if (!scratch && overlaps(address, n, commands.address, command_bytes()))
            throw std::runtime_error("scoped_write_command_alias");
        for (const auto& r : immutable)
            if (overlaps(address, n, r.address, r.bytes))
                throw std::runtime_error("scoped_write_input_alias");

        // Identical ranges may be written repeatedly in issue order. All
        // original snapshots are taken before any guest byte changes.
        auto next = spans.lower_bound(address);
        if (next != spans.end() && next->first == address) {
            if (dense || next->second != n) throw std::runtime_error("partial_scoped_write_overlap");
        } else {
            if ((next != spans.end() && next->first - address < n) ||
                (next != spans.begin() && address - std::prev(next)->first < std::prev(next)->second))
                throw std::runtime_error("partial_scoped_write_overlap");
            spans.emplace_hint(next, address, n);
        }
        const auto off = pending.size();
        original.resize(off + n);
        if (engine.memory().read(address, std::span(original).subspan(off, n)) != cpu::CopyResult::ok)
            throw std::runtime_error("unreadable_scoped_write_target");
        pending.insert(pending.end(), data.begin(), data.end());
        writes.push_back({address, off, n});
        // Dense writes have exclusive ownership. Even an exact later
        // attachment, release or scratch alias must fail before commit.
        if (dense) immutable.push_back({address, n});
        closed = false;
    }

public:
    ScopedWriteSet(cpu::Engine& cpu, const services::ScopedMap& owners,
                   const gpu::SubmissionCapture& capture, uint64_t descriptor,
                   const services::ScopedVm* vm = nullptr, bool postprocess = false)
        : engine(cpu), mappings(owners), reservations(vm),
          compute(postprocess ? ScopedComputeBudget::postprocess() : ScopedComputeBudget{}) {
        gpu::validate_submission(capture);
        if (capture.origin != gpu::Origin::live || !descriptor || descriptor % 8 ||
            descriptor > UINT64_MAX - 16 || !capture.commands.address)
            throw std::runtime_error("invalid_scoped_write_submission");
        commands = capture.commands;
        if (!owners.owns_virtual(commands.address, command_bytes()) ||
            !engine.gpu_readable(commands.address, command_bytes()) ||
            overlaps(commands.address, command_bytes(), descriptor, 16))
            throw std::runtime_error("invalid_scoped_write_submission");
        immutable.push_back({descriptor, 16});
        for (const auto* w : {&capture.vertex, &capture.fragment})
            if (!w->words.empty()) immutable.push_back({w->address, w->words.size() * sizeof(uint32_t)});
        for (const auto& r : capture.resources) immutable.push_back({r.address, r.bytes.size()});
    }
    ScopedWriteSet(const ScopedWriteSet&) = delete;
    ScopedWriteSet& operator=(const ScopedWriteSet&) = delete;

    // Large read-only images are consumed directly from paused shared
    // memory. Protect them before staging any sync or image outputs.
    void protect_image(uint64_t address, size_t bytes) {
        if (closed || !writes.empty() || !bytes || !mappings.owns_virtual(address, bytes) ||
            !engine.gpu_readable(address, bytes) || overlaps(address, bytes, commands.address, command_bytes()))
            throw std::runtime_error("invalid_scoped_image_input");
        immutable.push_back({address, bytes});
    }

    // Immutable geometry reads can straddle adjacent mappings at an
    // arbitrary vertex boundary. This never grants split write authority.
    void protect_geometry_input(uint64_t address, size_t bytes) {
        if (closed || !writes.empty() || bytes > gpu::indexed_range_payload_limit ||
            !mappings.covers_virtual(address,bytes) || !engine.gpu_readable(address,bytes) ||
            overlaps(address,bytes,commands.address,command_bytes()))
            throw std::runtime_error("invalid_scoped_image_input");
        immutable.push_back({address,bytes});
    }

    void protect_offscreen(uint64_t address, size_t bytes) {
        begin();
        if (!writes.empty() || overlaps(address, bytes, commands.address, command_bytes()))
            throw std::runtime_error("invalid_scoped_image_input");
        const auto chunk = offscreen_chunk(address, bytes, gpu::indexed_range_payload_limit);
        for (size_t off = 0; off < bytes; off += chunk)
            if (!mappings.owns_virtual(address + off, chunk) || !engine.gpu_readable(address + off, chunk))
                throw std::runtime_error("invalid_scoped_image_input");
        immutable.push_back({address, bytes});
        closed = false;
    }

    size_t size() const { return writes.size(); }
    size_t bytes() const { return pending.size(); }

    void stage(uint64_t address, std::span<const uint8_t> data) {
        begin();
        append(address, data, false);
    }
    // Preserve the untouched bytes of each structured record. Reuse the
    // large-store budget and exclusive overlap rules for whole tile ranges.
    void stage_strided_fill(uint64_t address, size_t records, size_t stride,
                            std::span<const uint8_t> value) {
        begin();
        constexpr size_t tile = 65536;
        if (!records || !stride || value.empty() || value.size() > stride ||
            records > (4u << 20) / stride || tile % stride || address % tile)
            throw std::runtime_error("invalid_scoped_fill_layout");
        const auto bytes = records * stride;
        if (bytes % tile || bytes > (8u << 20) - dense_bytes)
            throw std::runtime_error("invalid_scoped_fill_layout");
        // Structured fills can span maps, never arbitrary command
        // or attachment writes. Each tile remains independently
        // owned and is rechecked by commit before the first store.
        if (!mappings.owns_virtual(address, bytes) &&
            (!reservations || !reservations->contains(address, bytes) ||
             !mappings.covers_virtual(address, bytes)))
            throw std::runtime_error("unowned_scoped_fill");
        std::vector<uint8_t> data(tile);
        for (size_t off = 0; off < bytes; off += tile) {
            if (off) begin();
            check_target(address + off, tile);
            if (engine.memory().read(address + off, data) != cpu::CopyResult::ok)
                throw std::runtime_error("unreadable_scoped_write_target");
            for (size_t i = 0; i < tile; i += stride)
                std::memcpy(data.data() + i, value.data(), value.size());
            dense_bytes += tile;
            append(address + off, data, false, true);
        }
    }
    // One-level full-tile stores have their own aggregate allowance.
    void stage_dense_image(uint64_t address, std::span<const uint8_t> data) {
        begin();
        if (data.empty() || data.size() > (4u << 20) || data.size() > (8u << 20) - dense_bytes ||
            address % 65536 || data.size() % 65536)
            throw std::runtime_error("invalid_scoped_dense_image");
        dense_bytes += data.size();
        append(address, data, false, true);
    }
    // Stage each final offscreen plane only once. Share the dense budget
    // and reject any earlier or later writes to the same bytes.
    void stage_offscreen(uint64_t address, std::span<const uint8_t> data) {
        begin();
        if (data.size() > (8u << 20) - dense_bytes)
            throw std::runtime_error("invalid_scoped_offscreen_extent");
        const auto chunk = offscreen_chunk(address, data.size());
        for (size_t off = 0; off < data.size(); off += chunk) {
            if (off) begin();
            dense_bytes += chunk;
            append(address + off, data.subspan(off, chunk), false, true);
        }
    }
    // RGBA16Float uses one key per 256 bytes of tiled color. A captured
    // metadata page may be larger than that active prefix. Keep the page
    // exclusive, check its original tail and revalidate it at commit.
    void stage_rgba16_keys(uint64_t address, std::span<const uint8_t> data, size_t active) {
        begin();
        if (!active || active % 256 || address % 256 || active > data.size() ||
            (active != data.size() && (data.size() != 4096 || address % 4096)) ||
            !std::ranges::all_of(data.first(active), [](uint8_t k) { return k == 0xff; }))
            throw std::runtime_error("invalid_scoped_rgba16_keys");
        const auto start = original.size();
        append(address,data,false,true);
        if (!std::ranges::equal(data.subspan(active),std::span(original).subspan(start+active))) {
            closed = true;
            throw std::runtime_error("changed_scoped_key_padding");
        }
    }
    // Structured V# and disjoint UMA copy destinations share the dense
    // buffer budget and must each stay inside one mapping.
    void stage_compute_buffer(uint64_t address, std::span<const uint8_t> data) {
        begin();
        if (!compute.charge(data.size())) throw std::runtime_error("invalid_scoped_compute_extent");
        append(address, data, false, true);
    }
private:
    void stage_tiled(uint64_t address, std::span<const uint8_t> data, bool geometry) {
        begin();
        if (address % 65536 || data.size() % 65536 || !compute.charge(data.size(),geometry))
            throw std::runtime_error("invalid_scoped_compute_extent");
        const auto chunk = offscreen_chunk(address, data.size(), gpu::indexed_range_payload_limit);
        for (size_t off = 0; off < data.size(); off += chunk) {
            if (off) begin();
            append(address + off, data.subspan(off, chunk), false, true);
        }
    }
public:
    // The grid resolver proves a full storage image, including its padding.
    void stage_compute(uint64_t address, std::span<const uint8_t> data) {
        stage_tiled(address,data,false);
    }
    // The geometry plan proves exact DCC and HTILE replacements. Keep
    // metadata inside one mapping, even when the texel planes span tiles.
    void stage_geometry(uint64_t address, std::span<const uint8_t> data, ScopedGeometryPlane kind) {
        if (kind == ScopedGeometryPlane::color || kind == ScopedGeometryPlane::depth ||
            kind == ScopedGeometryPlane::stencil)
            return stage_tiled(address,data,true);
        begin();
        const bool keys = kind == ScopedGeometryPlane::keys;
        if ((!keys && kind != ScopedGeometryPlane::htile) ||
            address % (keys ? 4096 : 32768) || data.size() % (keys ? 256 : 32768) ||
            !compute.charge(data.size(),true))
            throw std::runtime_error("invalid_scoped_geometry_metadata");
        append(address,data,false,true);
    }
    // The indexed attachment or array validator proves a complete R64KBX
    // chain. Stage its resolved color and uncompressed keys together.
    // This allowance is separate from ordinary writes and display planes.
    void stage_mip_array(uint64_t address, std::span<const uint8_t> data,
                         uint64_t keys, std::span<const uint8_t> codes, bool single_layer = false) {
        begin();
        const size_t chain = (single_layer ? 1 : 6) * 6 * 65536;
        if (data.size() != chain || address % 65536 || codes.size() != chain/256 ||
            keys % 4096 || !std::ranges::all_of(codes, [](uint8_t v){ return v == 0xff; }) ||
            chain + codes.size() > (8u << 20) - mip_bytes)
            throw std::runtime_error("invalid_scoped_mip_array");
        const auto chunk = offscreen_chunk(address, chain);
        for (size_t off = 0; off < chain; off += chunk) {
            if (off) begin();
            mip_bytes += chunk;
            append(address + off, data.subspan(off, chunk), false, true);
        }
        begin();
        mip_bytes += codes.size();
        append(keys, codes, false, true);
    }
    // Each validated launch has exactly four destinations. Store only
    // active rows in shared memory. Padding is never copied or replaced.
    void stage_volume_clear(gpu::VolumeClearTarget target) {
        begin();
        constexpr size_t tile = 65536, limit = 4 * (64 * (tile/2) + 16384);
        gpu::volume_clear_detail::check(target);
        if (volume_bytes >= limit) throw std::runtime_error("scoped_volume_limit");
        const auto plane = target.color;
        const auto chunk = offscreen_chunk(plane.address,plane.bytes);
        for (size_t n = 0; n < plane.bytes; n += chunk) check_target(plane.address+n,chunk);
        std::array<uint8_t,tile/2> zero{};
        gpu::volume_clear_rows(target,[&](gpu::BufferRange row) {
            if (!closed) begin();
            if (row.bytes != zero.size()) throw std::runtime_error("invalid_scoped_volume_row");
            volume_bytes += zero.size();
            append(row.address,zero,false,true);
        });
        begin();
        std::array<uint8_t,16384> keys;
        keys.fill(0xff);
        volume_bytes += keys.size();
        append(target.keys.address,keys,false,true);
    }
    // Permit one checked display attachment in addition to the ordinary
    // packet budget. Keep the same alias checks and atomic rollback.
    void stage_attachment(uint64_t address, std::span<const uint8_t> data) {
        begin();
        if (attachment_bytes || data.empty() || data.size() > (64u << 20) ||
            address % 65536 || data.size() % 65536)
            throw std::runtime_error("invalid_scoped_attachment");
        attachment_bytes = data.size();
        append(address, data, false);
    }
    void stage_scratch(size_t nop_word_offset, uint64_t address, uint32_t value,
                       size_t consumed = std::dynamic_extent) {
        static_assert(std::endian::native == std::endian::little);
        begin();
        check_scratch(nop_word_offset, address, consumed);
        append(address, std::bit_cast<std::array<uint8_t, 4>>(value), true);
    }

    bool touches(gpu::BufferRange range) const noexcept {
        for (const auto& w : writes)
            if (overlaps(w.address,w.size,range.address,range.bytes)) return true;
        return false;
    }

    void commit() {
        begin();
        for (const auto& plane : split_offscreen)
            if (!reservations || !reservations->contains(plane.address, plane.bytes))
                throw std::runtime_error("unowned_scoped_offscreen");
        auto& memory = engine.memory();
        std::vector<uint8_t> live(command_bytes());
        if (!mappings.owns_virtual(commands.address, live.size()) ||
            !engine.gpu_readable(commands.address, live.size()) ||
            memory.read(commands.address, live) != cpu::CopyResult::ok ||
            std::memcmp(live.data(), commands.words.data(), live.size()))
            throw std::runtime_error("stale_scoped_commands");
        for (const auto& w : writes) {
            check_target(w.address, w.size);
            live.resize(w.size);
            if (memory.read(w.address, live) != cpu::CopyResult::ok ||
                std::memcmp(live.data(), original.data() + w.offset, w.size))
                throw std::runtime_error("stale_scoped_write_target");
        }
        size_t attempted = 0;
        try {
            for (const auto& w : writes) {
                ++attempted;
                if (memory.write(w.address, std::span(pending).subspan(w.offset, w.size)) != cpu::CopyResult::ok)
                    throw std::runtime_error("scoped_write_failed");
            }
        } catch (...) {
            bool restored = true;
            while (attempted) {
                const auto& w = writes[--attempted];
                try {
                    if (memory.write(w.address, std::span(original).subspan(w.offset, w.size)) != cpu::CopyResult::ok)
                        restored = false;
                } catch (...) { restored = false; }
            }
            if (!restored) throw std::runtime_error("scoped_write_rollback_failed");
            throw;
        }
    }
};
}
