#pragma once
#include "gpu/indexed_limits.hpp"
#include "../gpu/scoped_mip.hpp"
#include "../gpu/offline_display.hpp"
#include "gpu/submission.hpp"
#include "scoped_extra_inputs.hpp"
#include "gpu/indexed_mesh_reads.hpp"
#include "scoped_shader_key.hpp"
#include "gpu/scalar_views.hpp"
#include "gpu/indexed_attributes.hpp"
#include "gpu/indexed_packet.hpp"
#include "gpu/conditional_indirect.hpp"
#include "gpu/indexed_fetch.hpp"
#include "gpu/indexed_copy_views.hpp"
#include "gpu/indexed_bgra.hpp"
#include "gpu/indexed_unorm_array.hpp"
#include "gpu/indexed_small_texture.hpp"
#include "gpu/indexed_data_image.hpp"
#include "gpu/indexed_z16.hpp"
#include "gpu/indexed_r16_mip.hpp"
#include "gpu/indexed_sampled.hpp"
#include "gpu/indexed_sampled_volume.hpp"
#include "gpu/indexed_packed_volume.hpp"
#include "gpu/indexed_user_data.hpp"
#include "gpu/indexed_mip.hpp"
#include "gpu/indexed_float_planes.hpp"
#include "gpu/shader/program_sections.hpp"
#include "gpu/dcc.hpp"
#include "gpu/linear_color.hpp"
#include <string_view>
#include "gpu/scoped_volume_layout.hpp"
#include "gpu/indexed_r16_volume.hpp"
#include "gpu/tiled.hpp"
#include "gpu/vertex_range.hpp"
#include "services/scoped_map.hpp"
#include "services/scoped_shader.hpp"

#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <set>

namespace ps5::runtime::live_profile {
struct CapturedResources {
    std::vector<gpu::Resource> overflow;
    std::vector<gpu::BufferRange> missing;
};

// Observation only. The original packets, including unsupported ones, remain
// the sole source of execution order. Keep one instance per submission queue.
struct ScopedResourceRegisters {
    using Bank = std::map<uint32_t, uint32_t>;
    Bank sh, cx, uc;
    std::optional<Bank> saved;
    uint64_t index_base{}, draw_base{}, dispatch_base{};
    uint32_t index_type{UINT32_MAX}, index_count{}, instances{1};
    bool operator==(const ScopedResourceRegisters&) const = default;
};

struct ScopedResourceState {
    // Whole register files keep low/high descriptor words, saved context
    // and index parameters correlated across conditional calls.
    static constexpr size_t max_paths = 8;
    std::vector<ScopedResourceRegisters> paths{1};
};

namespace resource_detail {
using gpu::Word;
using gpu::Address;
using Words = std::span<const Word>;

inline Address pointer(Words w) {
    return Address(w[0]) | (Address(w[1]) << 32);
}

class Snapshotter {
    cpu::Engine& engine;
    const services::ScopedMap& mappings;
    gpu::SubmissionCapture& submission;
    const services::ScopedShader& shaders;
    using Registers = ScopedResourceRegisters;
    using Paths = std::vector<Registers>;
    using RegisterObserver = std::function<void(size_t, const Paths&, const Registers&)>;
    RegisterObserver observe;
    std::unique_ptr<Registers> root_writes;
    ScopedResourceState& queue;
    size_t fork_budget = 1u << 20; // aggregate register entries copied
    const gpu::OfflineDisplay* display;
    bool indexed_inputs = false;
    bool copy_inputs = false;
    size_t feedback_draw{}, feedback_copy{};
    CapturedResources result;
    size_t indirect_budget = 4ull << 20;
    std::set<Address> active_buffers;
    std::map<Address, std::vector<uint8_t>> data;
    std::set<std::pair<Address, size_t>> absent;
    std::set<Address> split_reads;
    std::set<std::pair<Word, Address>> programs;
    std::set<std::array<Word,2>> verified_primitives;
    std::set<std::array<Word,2>> verified_copies;
    std::map<std::array<Word,2>, gpu::IndexedFetchLayout> layouts;
    std::map<std::array<Word,2>, gpu::IndexedDescriptorLayout> pixel_layouts, vertex_layouts, compute_layouts;
    std::map<std::array<Word,2>, std::vector<Word>> mesh_entries;
    size_t index_budget = gpu::generic_vertex_budget;
    gpu::IndexedSnapshotBudget read_budget;
    size_t table_budget = 1ull << 20;

    void missing(Address base, size_t n) {
        if (!n || !absent.emplace(base, n).second) return;
        if (absent.size() > 4096) throw gpu::Error{"capture_dependency_limit", 0, base, n};
        result.missing.push_back({base, n});
    }

    // Requests can be repeated, nested or partially overlapping. Never
    // merge adjacent allocations. Never authorize a read from an address
    // alone, including references embedded in descriptor or index tables.
    enum class Source { mapping, registered_shader, color_plane, register_table, vertex_input };
    std::span<const uint8_t> fetch(Address base, size_t n, Source source = Source::mapping) {
        constexpr Address end = 1ull << 48;
        // A prior single-mapping miss must remain reported, but it does
        // not rule out fetching the same bytes as a read-only table.
        if (!n || (source != Source::register_table && absent.contains({base, n}))) return {};
        if (!base || base >= end || n > end - base) {
            missing(base, n);
            return {};
        }
        // Cache entries may also come from registered shader metadata
        // without a GPU mapping. A vertex input always needs its own proof.
        if (source == Source::vertex_input &&
            (!engine.gpu_readable(base,n) || !mappings.covers_virtual(base,n))) {
            missing(base,n);
            return {};
        }
        const bool split = source == Source::color_plane || source == Source::register_table ||
                           source == Source::vertex_input;
        auto first = data.upper_bound(base);
        if (first != data.begin()) {
            auto prev = std::prev(first);
            if (base - prev->first < prev->second.size()) first = prev;
        }
        if (first != data.end() && first->first <= base &&
            first->first + first->second.size() >= base + n) {
            // Cached read-only bytes grant no extra access to command buffers,
            // sync words or other ordinary operands.
            if (source == Source::mapping && split_reads.contains(first->first) &&
                !mappings.owns_virtual(base, n)) {
                missing(base,n);
                return {};
            }
            return std::span(first->second).subspan(base - first->first, n);
        }

        auto lo = base, hi = base + n;
        auto last = first;
        for (; last != data.end() && last->first < hi; ++last) {
            lo = std::min(lo, last->first);
            hi = std::max(hi, last->first + last->second.size());
        }
        const auto length = hi - lo;
        auto aliases = [&](Address a, size_t size) {
            return size && lo < a + size && a < hi;
        };
        for (const auto* buf : {&submission.commands, &submission.vertex, &submission.fragment}) {
            if (lo >= buf->address && hi - buf->address <= buf->words.size() * 4)
                return {reinterpret_cast<const uint8_t*>(buf->words.data()) + (base - buf->address), n};
            if (aliases(buf->address, buf->words.size() * 4)) {
                missing(base, n);
                return {};
            }
        }
        for (const auto& r : submission.resources) {
            if (lo >= r.address && hi - r.address <= r.bytes.size())
                return std::span(r.bytes).subspan(base - r.address, n);
            if (aliases(r.address, r.bytes.size())) {
                missing(base, n);
                return {};
            }
        }
        // A tiled plane may span remapped physical chunks. Require
        // complete virtual coverage and GPU permission over the exact
        // plane. This grants no command or write authority.
        const auto authorized = [&] {
            if (source == Source::registered_shader) return length == n;
            if (source == Source::vertex_input && length == n) return true;
            if (!engine.gpu_readable(lo, length)) return false;
            // Registered vertex inputs, indirect tables and image planes
            // may cross mappings only over the exact requested extent.
            // Never widen that permission to a union of partial overlaps.
            if (split && length == n)
                return mappings.covers_virtual(lo, length);
            return mappings.owns_virtual(lo, length);
        };
        if (data.size() >= gpu::indexed_range_count_limit || !authorized() || !read_budget.charge(length)) {
            missing(base, n);
            return {};
        }
        std::vector<uint8_t> bytes(length);
        if (engine.memory().read(lo, bytes) != cpu::CopyResult::ok) {
            missing(base, n);
            return {};
        }
        for (auto it = first; it != last; ++it) split_reads.erase(it->first);
        data.erase(first, last);
        if (split && !mappings.owns_virtual(lo,length))
            split_reads.insert(lo);
        auto it = data.emplace(lo, std::move(bytes)).first;
        return std::span(it->second).subspan(base-lo, n);
    }

    template<size_t N>
    static std::optional<std::array<Word, N>> at(const Registers::Bank& bank, Word slot) {
        std::array<Word, N> words;
        for (Word i = 0; i < N; ++i) {
            auto it = bank.find(slot + i);
            if (it == bank.end()) return {};
            words[i] = it->second;
        }
        return words;
    }

    void program(const Registers& state, Word slot) {
        const auto pair = at<2>(state.sh, slot);
        if (!pair) return;
        const auto entry = (pointer(*pair) & 0xffffffffffull) << 8;
        if (!entry || !programs.emplace(slot, pointer(*pair)).second) return;
        bool found = false;
        shaders.for_each_shader([&](const services::Shader::Record& r, size_t n, auto image) {
            const auto& regs = services::Shader::program_registers;
            if (r.type >= regs.size() || entry < r.code || entry - r.code >= n) return;
            if (regs[r.type] != slot) {
                // A fused GS has two entry points in one registered image.
                // Resolve the secondary pair with the same live proof as ES.
                if (slot != 0x88 || r.type != 2 || !shaders.owns_fused(r.code,n,true)) return;
                if (!shaders.verified_program(engine.memory(),{slot,(*pair)[0],slot+1,(*pair)[1]},
                        [&](Address a, size_t size, bool code) {
                            return code ? a == r.code && size == n : a == r.header && size == image.size();
                        })) return;
            }
            found = true;
            // Shader metadata may have been registered from the guest heap
            // or the image. Never follow pointers from a changed header.
            auto header = fetch(r.header, image.size(), Source::registered_shader);
            if (!std::ranges::equal(header, image)) {
                missing(r.header, image.size());
                return;
            }
            if (!engine.gpu_readable(r.code, n)) {
                missing(r.code, n);
                return;
            }
            // Copy layout before fetching code, which may coalesce snapshots.
            auto layout = !indexed_inputs && slot == 0xc8
                ? gpu::indexed_fetch_layout(r.header, header) : std::nullopt;
            auto descriptors = !indexed_inputs && slot == 8
                ? gpu::captured_pixel_layout(r.header, header) : std::nullopt;
            if (!indexed_inputs && slot == 0x20c)
                descriptors = gpu::captured_compute_layout(r.header, header);
            if (layout) descriptors = gpu::captured_vertex_layout(r.header, header);
            if (descriptors && !gpu::program_detail::relocated_program(
                    {r.header, {header.begin(),header.end()}}, slot, (*pair)[0], (*pair)[1],
                    gpu::program_detail::Sections::indexed))
                descriptors.reset();
            const auto code = fetch(r.code, n, Source::registered_shader);
            if (code.size() != n) return;
            const bool copy = !indexed_inputs && slot == 0x20c && entry == r.code && scoped_copy_kernel(code);
            if (slot != 0xc8 && !copy && !descriptors) return;
            // Shared code addresses do not authorize a different HI pair,
            // even for the legacy eight-word attribute path.
            const auto bound = shaders.verified_program(engine.memory(),
                {slot, (*pair)[0], slot+1, (*pair)[1]}, [&](Address a, size_t bytes, bool code) {
                    return code ? a == r.code && bytes == n : a == r.header && bytes == image.size();
                });
            if (!bound) return;
            if (copy) {
                verified_copies.insert(*pair);
                return;
            }
            if (descriptors) {
                auto& layouts_by_stage = slot == 8 ? pixel_layouts : slot == 0xc8 ? vertex_layouts : compute_layouts;
                layouts_by_stage.emplace(*pair, std::move(*descriptors));
                if (slot != 0xc8) return;
            }
            verified_primitives.insert(*pair);
            if (!indexed_inputs && slot == 0xc8 && r.type == 2 && n%4 == 0 && r.code%4 == 0) {
                const auto bytes = code.subspan(entry-r.code);
                auto& prefix = mesh_entries[*pair];
                prefix.resize(std::min<size_t>(1536,bytes.size()/4));
                if (!prefix.empty()) std::memcpy(prefix.data(),bytes.data(),prefix.size()*4);
            }
            if (layout) layouts.emplace(*pair, std::move(*layout));
        });
        if (!found) missing(entry, 4);
    }

    void vertex_data(const Registers& state, Words vertices, Word count, Address descriptor = 0) {
        // Indexed/indirect draws have no contiguous vertex count. Keep
        // the full validated stream in that case, including unused records.
        auto first = at<1>(state.uc, 0x24a);
        try {
            auto view = gpu::plan_vertex_range(vertices, count ? count : vertices[2],
                                               count && first ? first->front() : 0,
                                               gpu::FramePolicy::generic, descriptor);
            fetch(view.selected_address, view.selected_bytes);
        } catch (const gpu::Error&) {
            // The exact descriptor remains available for diagnostics.
        }
    }

    void standard_256_image(Words image) {
        if (const auto view = gpu::standard_256_view(image.first<8>()))
            fetch(view->address, view->bytes);
        else missing((Address(image[0]) << 8) | (Address(image[1] & 255) << 40), 4);
    }

    static bool data_control(Word control) {
        return gpu::indexed_data_control(control) || control == 0x91b00f2e;
    }

    void sampled_plane(Address address, size_t bytes) {
        // Split linear planes must meet the offscreen journal alignment.
        const bool aligned = !(address % 65536) && !(bytes % 65536);
        fetch(address,bytes,aligned ? Source::color_plane : Source::mapping);
    }

    void bgra_volume(std::span<const Word,8> d) {
        gpu::BufferRange tile;
        try { tile = gpu::indexed_bgra_volume(d).storage; }
        catch (const gpu::Error&) { return missing((pointer(d)<<8) & 0xffffffffffffull,4); }
        sampled_plane(tile.address,tile.bytes);
    }

    void data_image(std::span<const Word,8> d) {
        gpu::BufferRange color{}, keys{};
        try {
            if (d[3] == 0x91b00f2e) {
                const auto layout = gpu::indexed_bgra_layout(d);
                color = {layout.address,layout.bytes};
                keys = {layout.key_address,layout.key_bytes};
            } else {
                const auto layout = gpu::indexed_data_image(d);
                color = {layout.address,layout.bytes};
            }
        } catch (const gpu::Error&) {
            return missing((Address(d[0]) << 8) | (Address(d[1] & 255) << 40),4);
        }
        if (keys.bytes) fetch(keys.address,keys.bytes);
        if (d[3] == 0x90000f2e) sampled_plane(color.address,color.bytes);
        else fetch(color.address,color.bytes,Source::color_plane);
    }

    void linear_image(Words image) {
        // Same uncompressed single-level T# layout as gpu::resolve_image.
        const Address base = (Address(image[0]) << 8) | (Address(image[1] & 255) << 40);
        const Word width = 1 + ((image[1] >> 30) | ((image[2] & 0xfff) << 2));
        const Word height = 1 + ((image[2] >> 14) & 0x3fff);
        // Single-level R8_UINT copy source with a dense 256-byte-aligned pitch.
        if (image[3] == 0x90000204) {
            if ((image[1] & ~0xc00000ffu) != (5u << 20) || (image[2] & ~0x0fffcfffu) ||
                width % 256 || image[4] || (image[5] & ~0x00700000u) || image[6] || image[7])
                missing(base, 4);
            else fetch(base, Address(width)*height);
            return;
        }
        const Word pitch = image[4] ? image[4] + 1 : width;
        if ((image[1] & ~0xc00000ffu) != (56u << 20) || (image[2] & ~0x0fffcfffu) != (1u << 31) ||
            image[4] > 0x3fff || image[5] || image[6] || image[7] || pitch < width || pitch % 64)
            missing(base, 4);
        else fetch(base, Address(pitch)*height*4);
    }

    // AnyPS5 TextureTiling.cpp, DescribeSurface and ComputeThickLayout.
    // Only the byte extent is inferred. Selectors do not change allocation
    // size, and capturing a view does not imply renderer format support.
    void dcc_image_planes(std::span<const Word,8> image) {
        gpu::DccCaptureRanges ranges;
        const auto format = (image[1]>>20)&511;
        try {
            ranges = format == 50 ? gpu::indexed_packed_volume(image).ranges :
                format == 77 ? gpu::rgba32_dcc_sample_ranges(image) : gpu::rgba16_dcc_sample_ranges(image);
        }
        catch (const gpu::Error&) { return missing((pointer(image)<<8) & 0xffffffffffffull,4); }
        fetch(ranges.key_address,ranges.key_bytes);
        fetch(ranges.address,ranges.bytes,Source::color_plane);
    }

    void storage_image(Words image, bool graphics_sample = false) {
        if (image[3]==0xa0000f2e && ((image[1]>>20)&511)==56)
            return bgra_volume(image.first<8>());
        if (image[3]==0xd1800204 && ((image[1]>>20)&511)==7) {
            std::optional<gpu::IndexedZ16> z;
            try { z.emplace(gpu::indexed_z16(image.first<8>())); }
            catch (const gpu::Error&) { return missing((pointer(image)<<8) & 0xffffffffffffull,4); }
            return sampled_plane(z->address,z->bytes);
        }
        if (gpu::indexed_unorm_array_control(image[3])) {
            gpu::IndexedUnormArrayLayout layout;
            try { layout = gpu::indexed_unorm_array_layout(image); }
            catch (const gpu::Error&) { return missing((pointer(image)<<8) & 0xffffffffffffull,4); }
            // The tiled layout proves its own block alignment and padded extent.
            // Permit adjacent mappings only for this exact read-only image.
            fetch(layout.address,layout.bytes,Source::color_plane);
            return;
        }
        if (image[3] == 0xa1b00204) {
            // Capture the original selectors. The normalized writable view
            // may be bound only after the reflected shader is verified.
            std::optional<gpu::IndexedR16Volume> volume;
            try { volume = gpu::indexed_r16_volume(image.first<8>()); }
            catch (const gpu::Error&) { return missing((pointer(image)<<8) & 0xffffffffffffull,4); }
            fetch(volume->address,volume->bytes,Source::color_plane);
            return;
        }
        if (image[3] == 0xa1b00fac && (image[6] || image[7]))
            return dcc_image_planes(image.first<8>());
        const Address base = (Address(image[0]) << 8) | (Address(image[1] & 255) << 40);
        const Word width = 1 + ((image[1] >> 30) | ((image[2] & 0xfff) << 2));
        const Word height = 1 + ((image[2] >> 14) & 0x3fff);
        if (image[3] == 0xd0000f2e || image[3] == 0xd000022c ||
            image[3] == 0xd0000204 || image[3] == 0x9000022c) {
            gpu::LinearColor layout;
            try {
                layout = image[3] == 0xd0000f2e ? gpu::linear_bgra_image(image.first<8>())
                                                 : gpu::linear_data_image(image.first<8>());
            }
            catch (const gpu::Error&) { missing(base, 4); return; }
            fetch(layout.address, layout.bytes);
            return;
        }
        const Word format = (image[1] >> 20) & 511;
        const Word control = image[3] & ~0xfffu;
        if ((image[1] & ~0xdff000ffu) || (image[2] & ~0x0fffcfffu) ||
            image[4] > 0x1fff || image[5] != 0x700000 || image[6] || image[7]) {
            missing(base, 4);
            return;
        }
        const Address layers = image[4] + 1;
        // AnyPS5 TextureFormat and TextureTiling: single-level 64 KiB
        // blocks. A volume has depth blocks, an array has independent slices.
        if (!(base % 65536) && ((image[3] == 0xa0900004 && format == 11) || image[3] == 0xa0900204)) {
            std::optional<gpu::ScopedVolumeLayout> volume;
            try { volume = image[3] == 0xa0900204 ? gpu::scoped_sampled_volume_layout(image) : gpu::scoped_volume_layout(image); }
            catch (const gpu::Error&) { return missing(base,4); }
            fetch(volume->address, volume->bytes, Source::color_plane);
            return;
        }
        if (!(base % 65536) && image[3] == 0xd0900fac && format == 181) {
            // BC7: 64 x 64 elements, each covering 4 x 4 texels.
            fetch(base, layers * ((width+255)/256)*((height+255)/256)*65536);
            return;
        }
        if (image[3] == 0x90900f2e && (format == 56 || (graphics_sample && format == 130)) &&
            layers == 1 && !(base % 65536)) {
            // Standard 64 KiB BGRA8 UNORM and sRGB share 128 x 128 blocks.
            fetch(base, Address((width+127)/128)*((height+127)/128)*65536, Source::color_plane);
            return;
        }
        if (control == 0xa0000000 && format == 60) {
            fetch(base, Address((width + 63) & ~63u) * height * 4 * layers);
            return;
        }
        Word tile_width = 128, tile_height = 128;
        if (format == 5) tile_width = tile_height = 256;
        else if (format == 71) tile_height = 64;
        else if (format != 20 && format != 56 && format != 60 &&
                 !(format == 22 && image[3] == 0xd1800204)) {
            missing(base, 4);
            return;
        }
        if (base % 65536 || (control != 0xd1b00000 && control != 0xd1800000 &&
                             control != 0xa1b00000)) {
            missing(base, 4);
            return;
        }
        fetch(base, layers * 65536 * ((width + tile_width - 1) / tile_width) *
                    ((height + tile_height - 1) / tile_height));
    }

    Address surface_base(const Registers& state, Word lo, Word hi) const {
        auto low = at<1>(state.cx, lo);
        auto high = at<1>(state.cx, hi);
        if (!low || !high || high->front() > 255) return 0;
        return (Address(low->front()) << 8) | (Address(high->front()) << 40);
    }

    // AnyPS5 State.cpp decodeDepthPlane and DepthSurface.cpp
    // HtileMetadataBytes. Single-sample SW_64KB_Z_X, mip zero, one slice.
    void depth_targets(const Registers& state) {
        auto z = at<1>(state.cx, 0x10);
        auto dims = at<1>(state.cx, 7);
        auto view = at<1>(state.cx, 2);
        if (!z || !dims || !view || (view->front() & 0x3fffffffu) ||
            (z->front() & 0xf11fcu) != (24u << 4)) return;
        const auto format = z->front() & 3;
        if (format != 1 && format != 3) return;
        const Word width = (dims->front() & 0x3fff) + 1;
        const Word height = ((dims->front() >> 16) & 0x3fff) + 1;
        auto plane = [&](Word slot, Word tw, Word th, size_t block) {
            auto base = surface_base(state, slot, slot == 5 ? 0x1e : slot + 8);
            if (!base) return;
            if (base % block) missing(base, 4);
            else fetch(base, block * ((width + tw - 1) / tw) * ((height + th - 1) / th));
        };
        auto stencil = at<1>(state.cx, 0x11);
        for (Word slot : {0x12u, 0x14u}) {
            plane(slot, format == 1 ? 256 : 128, 128, 65536);
            if (stencil && (stencil->front() & 0x1001) == 1)
                plane(slot + 1, 256, 256, 65536);
        }
        if (z->front() & (1u << 29)) plane(5, 1024, 512, 32768);
    }

    void sampled_tiles(std::span<const Word,8> image, Word bank) {
        const auto format = (image[1] >> 20) & 511;
        if ((format == 71 || format == 77) && (image[6] || image[7]))
            return dcc_image_planes(image);
        if ((format==23 && image[3]==0x91b0022c) || (format==1 && image[3]==0x91b00204)) {
            gpu::DccCaptureRanges planes;
            try { planes = format==23 ? gpu::rg16_dcc_sample_ranges(image) : gpu::r8_dcc_sample_ranges(image); }
            catch (const gpu::Error&) { return missing((pointer(image)<<8) & 0xffffffffffffull,4); }
            fetch(planes.key_address,planes.key_bytes);
            return sampled_plane(planes.address,planes.bytes);
        }
        std::optional<gpu::DccLayout> packed;
        std::optional<gpu::TiledSurface> plain;
        try {
            if (!indexed_inputs && (image[6] & (1u << 21)))
                packed.emplace(gpu::dcc_sampled_layout(image));
            else if ((bank == 0x8c || bank == 0xc || bank == 0x240) && format == 77)
                plain = gpu::indexed_plain_rgba32_image(image);
            else plain = gpu::tiled_image_geometry(image, gpu::TiledFormatPolicy::compiled);
        } catch (const gpu::Error&) {
            missing((pointer(image) << 8) & 0xffffffffffffull, 4);
            return;
        }
        if (packed) {
            fetch(packed->key_address, packed->key_bytes);
            fetch(packed->address, packed->bytes, Source::color_plane);
        } else fetch(plain->address, plain->size);
    }

    void copy_destination(Address address) {
        if (!address || address % 4) return missing(address, 32);
        const auto raw = fetch(address, 32);
        if (raw.empty()) return;
        std::array<Word,8> descriptor;
        std::memcpy(descriptor.data(), raw.data(), 32);
        capture_destination(descriptor);
    }

    void capture_destination(std::span<const Word,8> descriptor) {
        if (const auto view = gpu::indexed_copy_destination(descriptor)) {
            const auto source = descriptor[3] == 0x90000204 || descriptor[3] == 0x9000022c
                              ? Source::mapping : Source::color_plane;
            fetch(view->color.address, view->color.bytes, source);
            if (view->keys.bytes) fetch(view->keys.address, view->keys.bytes);
        }
    }

    // R16 and strided R8 views can be inline or in extended compute tables.
    // Snapshot the declared records, including gaps. Reflection and the
    // commit journal separately verify permission to write.
    bool compute_records(Words d) {
        const Word stride = d[1] >> 16;
        const bool half = stride == 2 && (d[3] == 0xb004 || d[3] == 0xb204);
        const bool bytes = (stride == 4 || stride == 16) && d[3] == 0x5204;
        if (!d[2] || (!half && !bytes)) return false;
        const auto address = pointer(d) & 0xffffffffffffull;
        const auto length = size_t(d[2])*stride;
        if (address % std::min(4u,stride)) missing(address,length);
        else fetch(address,length);
        return true;
    }

    // Only called for a declared vertex V#. Capture the whole typed
    // view, not merely the index interval of the fixed-function fetch.
    bool vertex_records(Words d) {
        const Word stride = d[1] >> 16;
        const bool typed = (stride == 2 && (d[3] == 0xb204 || d[3] == 0xd204)) ||
            (stride == 4 && (d[3] == 0x16204 || d[3] == 0x1d22c ||
                             d[3] == 0x38fac || d[3] == 0x39fac)) ||
            (stride == 8 && d[3] == 0x47fac);
        if (!typed || !d[2]) return false;
        const auto address = pointer(d) & 0xffffffffffffull;
        const auto bytes = size_t(d[2])*stride;
        if (address % std::min(4u,stride)) missing(address,bytes);
        else fetch(address,bytes,Source::vertex_input);
        return true;
    }

    // Mixed compute reads are rooted at declared sampled Sharp slots.
    // Storage permissions are checked separately during execution and commit.
    void compute_sample(std::span<const Word,8> d) {
        if (d[3]==0xa0500f2e) return bgra_volume(d);
        if (gpu::indexed_data_control(d[3])) return data_image(d);
        const Address base = (Address(d[0])<<8) | (Address(d[1]&255)<<40);
        if (d[3]==0xd0900fac || d[3]==0xa0900204 || d[3]==0xa1b00204) return storage_image(d);
        if ((d[1]&~255u)==(56u<<20) && !d[2] && d[5]==0x700000 && !d[6] && !d[7]) {
            if (d[3]==0xb0100f2e && d[4]==5 && !(base%256)) fetch(base,6*256);
            if (d[3]==0xa1b00f2e && !d[4] && !(base%65536)) fetch(base,65536,Source::color_plane);
        }
        // Single-layer packed 11:11:10 view. Each layer includes the two
        // small mip blocks and four base blocks. DCC uses one byte per 256.
        if (d[3]==0x91b003ac && (d[1]&~255u)==0xc2200000 && d[2]==0x3fc03f &&
            !d[4] && d[5]==0x700080 && (d[6]&0xffffff)==0x6b0000 && !(base%65536)) {
            const Address keys=(Address(d[7])<<16)|(Address(d[6]>>24)<<8);
            if (keys%4096) return missing(keys,4);
            fetch(base,6*65536,Source::color_plane);
            fetch(keys,6*256);
        }
    }

    void compute_image_input(std::span<const Word,8> d, bool writable) {
        if (writable && d[3]==0x90500fac && ((d[1]>>20)&511)==71) {
            gpu::IndexedMipLayout layout;
            try { layout = gpu::indexed_mip_layout(d); }
            catch (const gpu::Error&) { return missing((pointer(d)<<8) & 0xffffffffffffull,4); }
            fetch(layout.address,layout.bytes,Source::color_plane);
        } else if (writable && (d[3]==0x909003ac || d[3]==0x90900fac) && gpu::indexed_float_sample_control(d)) {
            gpu::DccCaptureRanges image;
            try { image = gpu::indexed_float_sample_ranges(d); }
            catch (const gpu::Error&) { return missing((pointer(d)<<8)&0xffffffffffffull,4); }
            fetch(image.address,image.bytes,Source::color_plane);
        } else if (((d[1]>>20)&511) == 13 && gpu::indexed_r16_mip_control(d[3])) {
            gpu::IndexedR16Mip layout;
            try { layout = gpu::indexed_r16_mip(d); }
            catch (const gpu::Error&) { return missing((pointer(d)<<8) & 0xffffffffffffull,4); }
            fetch(layout.address,layout.bytes,Source::color_plane);
        } else if (!writable) compute_sample(d);
        else if (d[3]==0xd1b003ac || d[3]==0x9000022c) capture_destination(d);
    }

    void sampled_input(std::span<const Word,8> d, Word bank) {
        if (bank==0xc && d[3]==0xb1b803ac) {
            gpu::DccCaptureRanges planes;
            try { planes = gpu::packed_cube_view(d); }
            catch (const gpu::Error&) { return missing((pointer(d)<<8) & 0xffffffffffffull,4); }
            fetch(planes.key_address,planes.key_bytes);
            return sampled_plane(planes.address,planes.bytes);
        }
        if (bank==0xc && (gpu::indexed_r16_chain_control(d[3]) || d[3]==0xb0100f2e)) {
            gpu::BufferRange range;
            try {
                if (gpu::indexed_r16_chain_control(d[3])) {
                    const auto chain = gpu::indexed_r16_chain(d);
                    range = {chain.address,chain.bytes};
                } else range = gpu::indexed_unit_bgra_cube(d);
            } catch (const gpu::Error&) { return missing((pointer(d)<<8) & 0xffffffffffffull,4); }
            return sampled_plane(range.address,range.bytes);
        }
        if ((bank == 0xc || (bank == 0x8c && d[3]==0x90900fac)) && gpu::indexed_float_sample_control(d)) {
            gpu::DccCaptureRanges planes;
            try { planes = gpu::indexed_float_sample_ranges(d); }
            catch (const gpu::Error&) { return missing((pointer(d)<<8) & 0xffffffffffffull,4); }
            if (planes.key_bytes) fetch(planes.key_address,planes.key_bytes);
            return sampled_plane(planes.address,planes.bytes);
        }
        if (bank != 0x240 && gpu::indexed_small_texture_control(d[3])) {
            gpu::IndexedUnormArrayLayout layout;
            try { layout = gpu::indexed_small_texture_layout(d); }
            catch (const gpu::Error&) { return missing((pointer(d)<<8) & 0xffffffffffffull,4); }
            return sampled_plane(layout.address,layout.bytes);
        }
        if ((bank == 0x8c || bank == 0xc) && gpu::indexed_mip_control(d[3])) {
            gpu::IndexedMipLayout layout;
            try { layout = gpu::indexed_mip_layout(d); }
            catch (const gpu::Error&) { return missing((pointer(d)<<8) & 0xffffffffffffull,4); }
            return sampled_plane(layout.address,layout.bytes);
        }
        const bool graphics = bank != 0x240;
        if (graphics && gpu::indexed_unorm_array_control(d[3])) storage_image(d);
        else if (graphics && data_control(d[3])) data_image(d);
        else if (graphics && gpu::indexed_bgra_volume_control(d[3])) bgra_volume(d);
        else if (d[3] == 0x90100fac || d[3] == 0x90100f2e || d[3] == 0xd0100fac) standard_256_image(d);
        else if (d[3] == 0x90000fac) linear_image(d);
        else if (d[3] == 0xa1b00204 || d[3] == 0xa0900204 || d[3] == 0x90900f2e || (d[3] == 0xa1b00fac && (d[6] || d[7])))
            storage_image(d,graphics);
        else if (d[3] == 0x91b00fac || d[3] == 0x91b0022c || (d[3] == 0x91b00204 && ((d[1]>>20)&511)==1)) sampled_tiles(d,bank);
    }

    // The declared EUD pointer is relative to the stage user bank. Copy its
    // table before fetching any nested ranges which could coalesce with it.
    void extended_inputs(const Registers& state, const gpu::IndexedDescriptorLayout& layout, Word bank) {
        const auto slot = at<2>(state.sh, bank + layout.pointer);
        if (!slot) return;
        const auto base = pointer(*slot);
        if (!base || base % 4) return missing(base, layout.words*4);
        const auto raw = fetch(base, layout.words*4);
        if (raw.empty()) return;
        std::array<Word,gpu::indexed_pixel_eud_words> table{};
        std::memcpy(table.data(), raw.data(), raw.size());
        for (auto offset : layout.buffers) {
            const auto d = Words(table).subspan(offset,4);
            if (bank == 0x8c && vertex_records(d)) continue;
            if (bank == 0x240 && compute_records(d)) continue;
            if (bank == 0x240 && (d[3] == 0x14204 || d[3] == 0x14004) &&
                d[1] >> 16 == 4 && d[2]) {
                fetch(pointer(d) & 0xffffffffffffull, size_t(d[2])*4);
                continue;
            }
            if (d[3] != 0x4dfac) continue;
            std::optional<gpu::Float4Buffer> buffer;
            try { buffer.emplace(d,d[2]); }
            catch (const gpu::Error&) { missing(pointer(d) & 0xffffffffffffull, 4); continue; }
            fetch(buffer->address(), buffer->size_bytes());
        }
        for (auto offset : layout.images) {
            const auto d = Words(table).subspan(offset,8);
            if (bank==0x240)
                compute_image_input(d.first<8>(),std::ranges::find(layout.rw_images,offset)!=layout.rw_images.end());
            sampled_input(d.first<8>(), bank);
        }
    }

    // Restrict pointer chasing to the same descriptor encodings consumed by
    // the generic GPU views. A random scalar pair is not a guest allocation.
    void bindings(const Registers& state, bool compute, Word count = 0, bool indexed = false) {
        if (!compute) {
            const auto es = at<2>(state.sh,0xc8);
            if (es && shaders.fused_address((*es)[0],(*es)[1])) {
                const auto gs = at<2>(state.sh,0x88);
                if (!gs || !shaders.fused_entries_match(engine.memory(),(*es)[0],(*es)[1],(*gs)[0],(*gs)[1]))
                    throw gpu::Error{"invalid_fused_program_pair",0};
            }
        }
        for (Word slot : services::Shader::program_registers)
            if (slot && (slot == 0x20c) == compute) program(state, slot);
        Word pixel_words = 32;
        Word sampled_bgra_volume_slots = 0;
        std::optional<Word> extended_pointer;
        if (indexed && !indexed_inputs) {
            const auto pair = at<2>(state.sh, 8);
            const auto rsrc = at<1>(state.sh, 0xb);
            if (rsrc) {
                pixel_words = ((rsrc->front() >> 1) & 31) | ((rsrc->front() >> 22) & 32);
                if (pixel_words > 32) throw gpu::Error{"stage_user_count_overflow", 0};
            }
            const auto it = pair ? pixel_layouts.find(*pair) : pixel_layouts.end();
            // A direct R8_UNORM or R32_FLOAT sampled image occupies pixel users 0..7.
            // Compute has a distinct R8_UINT view with the same selectors.
            if (rsrc && !(rsrc->front() >> 28) && pixel_words >= 8 &&
                (it == pixel_layouts.end() ||
                 std::ranges::find(it->second.direct_images,0) != it->second.direct_images.end())) {
                if (const auto d = at<8>(state.sh,0xc); d && (*d)[3] == 0x90000204) {
                    std::optional<gpu::LinearColor> layout;
                    try {
                        layout = ((*d)[1] & ~0xc00000ffu) == (22u << 20)
                            ? gpu::linear_r32_image(*d) : gpu::linear_r8_image(*d);
                    }
                    catch (const gpu::Error&) { missing((pointer(*d) << 8) & 0xffffffffffffull,4); }
                    if (layout) sampled_plane(layout->address,layout->bytes);
                }
            }
            if (it != pixel_layouts.end()) {
                if (it->second.words) extended_pointer = it->second.pointer;
                if (rsrc && !(rsrc->front() >> 28)) {
                    if (extended_pointer && *extended_pointer+2 <= pixel_words) extended_inputs(state, it->second, 0xc);
                    for (Word at_word : it->second.direct_images) {
                        if (at_word+8 > pixel_words) continue;
                        const auto d = at<8>(state.sh,0xc+at_word);
                        if (d && gpu::indexed_bgra_volume_control((*d)[3])) sampled_bgra_volume_slots |= 1u << at_word;
                        else if (d && (gpu::indexed_float_sample_control(*d) || gpu::indexed_mip_control((*d)[3]) ||
                                       gpu::indexed_small_texture_control((*d)[3]) ||
                                       gpu::indexed_r16_chain_control((*d)[3]) || (*d)[3]==0xb0100f2e ||
                                       ((*d)[3]==0x90900f2e && (((*d)[1]>>20)&511)==130) ||
                                       (*d)[3]==0xb1b803ac)) sampled_input(*d,0xc);
                        else if (d && gpu::indexed_unorm_array_control((*d)[3])) storage_image(*d);
                        else if (d && data_control((*d)[3])) data_image(*d);
                    }
                }
            }
        }
        if (copy_inputs && compute) {
            const auto uniform = at<4>(state.sh, 0x248);
            const auto target = at<2>(state.sh, 0x24c);
            if (!uniform || !target) throw std::runtime_error("missing_copy_descriptors");
            // Overlapping final constant lane and first descriptor word
            // share a single immutable snapshot in the paused submission.
            const gpu::Float4Buffer constants(*uniform, 3);
            fetch(constants.address(), constants.size_bytes());
            fetch(pointer(*target), 32);
            return;
        }
        if (indexed_inputs && compute) {
            const auto resource = at<1>(state.sh, 0x213);
            if (resource && resource->front() == 0x90) {
                // The eight-word buffer kernels load either one or four
                // dwords. Never consume stale image words above their bank.
                const auto pair = at<2>(state.sh, 0x20c);
                const auto user = at<8>(state.sh, 0x240);
                if (!pair || !user) throw std::runtime_error("missing_compute_user_data");
                const auto entry = (pointer(*pair) & 0xffffffffffull) << 8;
                const auto it = data.find(entry);
                std::array<Word,scoped_extra_words> code{};
                if (it == data.end() || it->second.size() < sizeof(code))
                    throw std::runtime_error("missing_indexed_buffer_program");
                std::memcpy(code.data(), it->second.data(), sizeof(code));
                const auto input = scoped_extra_input(code, *user);
                if (!input) throw std::runtime_error("unsupported_indexed_buffer_program");
                fetch(input->address, input->bytes);
                return;
            }
            // The first eight image words describe a write-only image. Keep
            // the float4 read immutable even if it aliases that output.
            // Full stream observation still snapshots the original image.
            const auto uniform = at<4>(state.sh, 0x248);
            if (!uniform) throw std::runtime_error("missing_compute_user_data");
            const gpu::Float4Buffer constants(*uniform, 1);
            fetch(constants.load_address<4>(0), 16);
            return;
        }
        const auto primitive = at<2>(state.sh, 0xc8);
        const bool declared = indexed && primitive && layouts.contains(*primitive);
        // For every verified VS, including draws inside predicated IBs,
        // RSRC2 bounds the live user bank. Ignore leftover descriptors.
        const gpu::IndexedDescriptorLayout* vertex_layout = nullptr;
        Word vertex_words = 32;
        if (!compute && primitive && verified_primitives.contains(*primitive)) {
            if (auto rsrc = at<1>(state.sh, 0x8b)) {
                const auto r = rsrc->front();
                vertex_words = ((r >> 1) & 31) | ((r >> 22) & 32);
                if (vertex_words > 32) throw gpu::Error{"stage_user_count_overflow", 0};
                if (declared) {
                    const auto it = vertex_layouts.find(*primitive);
                    if (it != vertex_layouts.end()) {
                        vertex_layout = &it->second;
                        const auto& fetch_layout = layouts.at(*primitive);
                        if ((!vertex_layout->words || vertex_layout->pointer+2 <= vertex_words) &&
                            ((vertex_layout->procedural && fetch_layout.semantics.empty() && vertex_words>=12) ||
                             (fetch_layout.buffers+2 <= vertex_words && fetch_layout.attributes+2 <= vertex_words))) {
                            if (vertex_layout->words) extended_inputs(state, *vertex_layout, 0x8c);
                            for (Word slot : vertex_layout->direct_images)
                                if (slot+8 <= vertex_words)
                                    if (auto d = at<8>(state.sh,0x8c+slot)) sampled_input(*d,0x8c);
                        }
                    }
                }
            }
        }
        // ShaderRegistry.cpp::PlanRegistered uses the low five count bits
        // for compute. A short dispatch can leave old image words above it.
        const auto compute_rsrc = at<1>(state.sh, 0x213);
        const Word compute_words = compute_rsrc ? (compute_rsrc->front() >> 1) & 31 : 32;
        if (compute) {
            const auto pair = at<2>(state.sh, 0x20c);
            const auto it = pair ? compute_layouts.find(*pair) : compute_layouts.end();
            if (it != compute_layouts.end() && it->second.words) {
                extended_pointer = it->second.pointer;
                if (compute_rsrc && *extended_pointer + 2 <= compute_words) {
                    extended_inputs(state, it->second, 0x240);
                    for (Word slot : it->second.direct_images) {
                        const auto& rw = it->second.direct_rw_images;
                        if (slot+8>compute_words) continue;
                        if (auto d=at<8>(state.sh,0x240+slot)) {
                            compute_image_input(*d,std::ranges::find(rw,slot)!=rw.end());
                        }
                    }
                }
            }
        }
        // The two authenticated copy kernels read the output T# indirectly
        // through s[12:13]. A final constant lane may overlap its first word.
        if (compute && compute_rsrc && compute_rsrc->front() == 0xb9c) {
            const auto pair = at<2>(state.sh, 0x20c);
            if (pair && verified_copies.contains(*pair)) {
                const auto user = at<14>(state.sh, 0x240);
                if (!user) throw gpu::Error{"missing_compute_user_data", 0};
                copy_destination(pointer(std::span(*user).last<2>()));
            }
        }
        bool direct_vertex_float4 = false;
        for (Word bank : {0x0cu, 0x4cu, 0x8cu, 0x10cu, 0x240u}) {
            if ((bank == 0x240) != compute) continue;
            const Word bound = compute ? compute_words : bank == 0x8c ? vertex_words : bank == 0xc ? pixel_words : 32;
            for (Word i = 0; i + 4 <= bound; i += 4) {
                // The declared T#s were handled above. Never reinterpret a
                // fetch/EUD pointer, sampler or texture suffix as a V#.
                if (bank == 0x8c && vertex_layout &&
                    std::ranges::find(vertex_layout->direct_buffers,i) == vertex_layout->direct_buffers.end()) continue;
                auto overlaps_pointer = [&](Word size) {
                    return (bank == 0xc || bank == 0x240) && extended_pointer && i < *extended_pointer + 2 && *extended_pointer < i + size;
                };
                if (overlaps_pointer(4)) continue;
                auto image_words = [&] {
                    return !(bank == 0x8c && vertex_layout) && i + 8 <= bound && !overlaps_pointer(8) ? at<8>(state.sh, bank + i) : std::nullopt;
                };
                const auto desc = at<4>(state.sh, bank + i);
                if (!desc) continue;
                auto& d = *desc;
                if (bank == 0x8c && vertex_layout && vertex_records(d)) continue;
                // Require the full declared image before resolving either plane.
                // Registers outside the live bank and EUD pointers are not descriptors.
                if ((d[3] == 0xa1b00fac || d[3] == 0x91b00fac) &&
                    (((d[1] >> 20) & 511) == 71 || (d[3] == 0xa1b00fac && ((d[1] >> 20) & 511) == 50)) &&
                    i+8 <= bound && !overlaps_pointer(8) &&
                    !image_words()) {
                    missing((pointer(d) << 8) & 0xffffffffffffull,4);
                    continue;
                }
                const auto stride = d[1] >> 16;
                const auto address = pointer(d) & 0xffffffffffffull;
                // A registered indexed vertex program may load an entire
                // RG32_FLOAT buffer dynamically, independently of its fetch table.
                if (indexed && bank == 0x8c && stride == 8 && d[3] == 0x4022c && d[2] &&
                    primitive && verified_primitives.contains(*primitive)) {
                    const auto rsrc = at<1>(state.sh, 0x8b);
                    if (rsrc && !(rsrc->front() >> 28)) fetch(address, size_t(stride) * d[2]);
                    continue;
                }
                // Embedded fetch programs also read typed buffers within
                // the declared banks. Ignore stale trailing registers.
                if (declared && (bank == 0x8c || bank == 0xc)) {
                    const auto rsrc = at<1>(state.sh, bank-1);
                    const auto r = rsrc ? rsrc->front() : 0;
                    const auto words = ((r >> 1) & 31) | ((r >> 22) & 32);
                    if (words <= 32 && i + 4 <= words && d[2] &&
                        ((stride == 16 && d[3] == 0x5204) || // R8_UINT
                         (stride == 4 && (d[3] == 0x1d22c || d[3] == 0x39fac)))) { // RG16F, RGBA8_SNORM
                        fetch(address, size_t(stride) * d[2],
                              bank == 0x8c ? Source::vertex_input : Source::mapping);
                        continue;
                    }
                    if (bank == 0xc && words <= 32 && i + 8 <= words &&
                        (d[3] == 0x90900f2e || (!(r >> 28) && data_control(d[3])))) {
                        if (auto image = image_words()) {
                            if (d[3] == 0x90900f2e) storage_image(*image,true);
                            else data_image(*image);
                        }
                        i += 4;
                        continue;
                    }
                }
                if (compute && compute_rsrc && compute_records(d)) continue;
                if (compute && compute_rsrc && d[2] && d[3] == 0x14204 && stride == 256) {
                    fetch(address, size_t(stride) * d[2]);
                } else if (((d[3] == 0x14204 || d[3] == 0x14004) && stride == 4) ||
                    (d[3] == 0x5004 && stride == 1)) {
                    fetch(address, size_t(stride) * d[2]);
                } else if (d[3] == 0xd0100fac) {
                    if (auto image = image_words()) standard_256_image(*image);
                    i += 4;
                } else if (d[3] >> 28 == 13 || d[3] >> 28 == 10 ||
                           (compute && !i && d[3] == 0x9000022c)) {
                    if (auto image = image_words()) {
                        if (bank == 0xc && (sampled_bgra_volume_slots & (1u << i))) bgra_volume(*image);
                        else storage_image(*image);
                    }
                    i += 4;
                } else if (d[3] == 0x0004dfac && stride == 32 && bank == 0x4c) {
                    if (auto pair = at<8>(state.sh, bank + i)) vertex_data(state, *pair, count);
                } else if ((d[3] == 0x90990f2e || d[3] == 0x90970f2e) && bank == 0xc && !i) {
                    if (auto image = image_words()) {
                        if (gpu::scoped_mip_descriptor(*image))
                            fetch(Address(d[0]) << 8, gpu::scoped_mip_bytes);
                        else if (gpu::scoped_rect_mip_descriptor(*image))
                            fetch(Address(d[0]) << 8, gpu::scoped_rect_mip_bytes);
                        else if (gpu::scoped_small_mip_descriptor(*image))
                            fetch(Address(d[0]) << 8, gpu::scoped_small_mip_bytes);
                    }
                    i += 4;
                } else if (d[3] == 0x90100fac || d[3] == 0x90100f2e) {
                    if (auto image = image_words()) standard_256_image(*image);
                } else if (d[3] == 0x90000fac || (compute && compute_rsrc && !i && d[3] == 0x90000204)) {
                    if (auto image = image_words()) linear_image(*image);
                    if (d[3] == 0x90000204) i += 4;
                } else if (d[3] == 0x01014fac) {
                    try {
                        auto b = gpu::describe_buffer(d, d[2]);
                        fetch(b.address, b.size);
                    } catch (const gpu::Error&) { missing(address, 4); }
                } else if ((d[3] == 0x0004dfac || d[3] == 0x0004bfac) && stride == 16 && d[2]) {
                    // A complete Float4Buffer in VS users 8..11 occupies
                    // both legacy pointer pairs. Its stride and format put
                    // both pairs outside PrimitiveViews' 48-bit address domain.
                    if (bank == 0x8c && i == 8 && d[3] == 0x4dfac)
                        direct_vertex_float4 = true;
                    fetch(address, size_t(stride) * d[2]);
                } else if (auto image = image_words();
                           image && (d[3] == 0x91b00fac || d[3] == 0x91b0022c || (d[3] == 0x91b00204 && ((d[1]>>20)&511)==1))) {
                    sampled_tiles(*image,bank);
                }
            }
        }
        if (compute) return;
        if (auto pair = at<2>(state.sh, 0x94);
            !declared && !direct_vertex_float4 && vertex_words >= 10 && pair && pointer(*pair)) {
            const auto address = pointer(*pair);
            auto raw = fetch(address, 32);
            if (!raw.empty()) {
                std::array<Word, 8> vertices;
                std::memcpy(vertices.data(), raw.data(), raw.size());
                vertex_data(state, vertices, count, address);
            }
            if (auto selectors = at<2>(state.sh, 0x96); vertex_words >= 12 && selectors && pointer(*selectors))
                fetch(pointer(*selectors), 8);
        }
        if (indexed_inputs) return; // Display attachment and CMASK are journal outputs.
        depth_targets(state);
        for (Word i = 0; i < 8; ++i) {
            auto base = at<1>(state.cx, 0x318 + i*15);
            auto hi = at<1>(state.cx, 0x390 + i);
            auto info = at<1>(state.cx, 0x31c + i*15);
            auto dims = at<1>(state.cx, 0x3b0 + i);
            const auto mode = at<1>(state.cx, 0x3b8 + i);
            const auto read_cx = [&](Word reg) -> std::optional<Word> {
                if (const auto value = at<1>(state.cx, reg)) return value->front();
                return {};
            };
            if (base && info && info->front() && mode && (mode->front() & ~0x1fffu) == 0x4ec6c000) {
                gpu::DccCaptureRanges ranges;
                try {
                    ranges = info->front() == 0x10008024 ? gpu::indexed_packed_volume_target(read_cx,i).ranges :
                        gpu::rgba16_dcc_volume_ranges(read_cx,i);
                }
                catch (const gpu::Error&) {
                    missing((Address(base->front()) << 8) | (hi ? Address(hi->front() & 255) << 40 : 0),4);
                    continue;
                }
                fetch(ranges.key_address,ranges.key_bytes);
                fetch(ranges.address,ranges.bytes,Source::color_plane);
                continue;
            }
            if (!base || !hi || !info || !dims || hi->front() > 255 ||
                (dims->front() >> 28 && info->front() != 0x10040718)) continue;
            Address target = (Address(base->front()) << 8) | (Address(hi->front()) << 40);
            if (!target || !info->front()) continue;
            const Word width = 1 + ((dims->front() >> 14) & 16383);
            const Word height = 1 + (dims->front() & 16383);
            if (mode && mode->front() == 0x09000000 && info->front() == 0x8028 && !(width % 64)) {
                fetch(target, Address(width)*height*4);
                continue;
            }
            if (mode && mode->front() == 0x4dc00000 &&
                (info->front() == 0x8004 || info->front() == 0x8828 || info->front() == 0x40714)) {
                gpu::LinearColor layout;
                try {
                    if (info->front() == 0x8004) layout = gpu::linear_r8_target_from_cx(read_cx, i);
                    else if (info->front() == 0x8828) layout = gpu::linear_bgra_target_from_cx(read_cx, i);
                    else layout = gpu::linear_rg16_target_from_cx(read_cx, i);
                }
                catch (const gpu::Error&) { missing(target, 4); continue; }
                fetch(layout.address, layout.bytes);
                continue;
            }
            if (!mode || mode->front() != 0x4dc6c000) { missing(target, 4); continue; }
            if (info->front() == 0x40738) {
                try {
                    const auto layout = gpu::indexed_plain_float_target(read_cx,i);
                    fetch(layout.address,layout.size);
                } catch (const gpu::Error&) { missing(target,4); }
                continue;
            }
            // CB_COLOR_INFO swap does not affect byte extent. Fast-clear
            // adds separate pipe-aligned metadata (AnyPS5 DecodeColorBuffer,
            // CmaskLayout), never a substitute for the original color bytes.
            if (info->front() & 0x2000) {
                auto view = at<1>(state.cx, 0x31b + i*15);
                auto attr = at<1>(state.cx, 0x31d + i*15);
                auto mask = surface_base(state, 0x31f + i*15, 0x398 + i);
                if (!view || !attr || view->front() || attr->front() || !mask || mask % 4096) {
                    missing(mask, 4);
                    continue;
                }
                fetch(mask, 4096ull * ((width + 1023) / 1024) * ((height + 511) / 512));
            }
            if (info->front() & (1u << 28)) {
                std::optional<gpu::DccCaptureRanges> layout;
                try {
                    if (info->front()==0x10040718 && !(dims->front()>>28))
                        layout.emplace(gpu::indexed_rgb11_target_ranges(read_cx,i));
                    else layout.emplace(gpu::dcc_capture_ranges(read_cx,i));
                }
                catch (const gpu::Error&) { missing(target, 4); continue; }
                fetch(layout->key_address, layout->key_bytes);
                fetch(layout->address, layout->bytes, Source::color_plane);
                continue;
            }
            gpu::TiledPixelFormat format;
            switch (info->front() & ~0x2000u) {
            case 0x8828:
            case 0x8028: format = gpu::TiledPixelFormat::rgba8_unorm; break;
            case 0x40730: format = gpu::TiledPixelFormat::rgba16_float; break;
            case 0x40714: format = gpu::TiledPixelFormat::rg16_float; break;
            default: missing(target, 4); continue;
            }
            try {
                auto surface = gpu::color_tiles(target, width, height, format);
                fetch(surface.address, surface.size);
            } catch (const gpu::Error&) { missing(target, 4); }
        }
    }

    void declared_fetch(const Registers& state, const gpu::IndexedFetchLayout& layout,
                        Word words, Words effective) {
        std::vector<Word> bank;
        for (Word i = 0; i < words; ++i) {
            const auto value = at<1>(state.sh, 0x8c+i);
            if (!value) return;
            bank.push_back(value->front());
        }
        gpu::observe_indexed_fetch_streams(layout, bank, effective,
            [&](Address a, size_t n) { return fetch(a, n); },
            [&](Address a, size_t n) { return fetch(a, n, Source::vertex_input); }, state.instances);
    }

    void mesh_reads(const Registers& state, Word words, Words code, gpu::MeshReadPolicy policy) {
        std::array<Word,32> users{};
        for (Word i=0; i<words; ++i) {
            const auto it = state.sh.find(0x8c+i);
            if (it == state.sh.end()) return;
            users[i] = it->second;
        }
        gpu::mesh_scalar_reads(code,Words(users).first(words),[&](Address a,size_t n) {
            return fetch(a,n);
        }, policy);
        if (policy != gpu::MeshReadPolicy::indexed) return;
        const auto merged = at<2>(state.sh,0x82);
        if (!merged) return;
        std::array<Word,12> descriptors{};
        const auto complete = gpu::indexed_mesh_merged_reads(code,pointer(*merged),[&](Address a,size_t n) {
            const auto data = fetch(a,n);
            if (data.size()==sizeof(descriptors))
                std::memcpy(descriptors.data(),data.data(),sizeof(descriptors));
            return data;
        });
        if (!complete) return;
        // Fetches may coalesce the source region. Use the immutable copy above.
        for (size_t i=0; i<descriptors.size(); i+=4) {
            const auto range = gpu::indexed_mesh_merged_buffer(Words(descriptors).subspan(i,4));
            if (range) fetch(range->address,range->bytes);
        }
    }

    void automatic_attributes(const Registers& state, Word count) {
        // Only full queue draws with registered fetch metadata reach this
        // path. Consecutive IDs need their two extrema, no index allocation.
        const auto primitive = at<2>(state.sh, 0xc8);
        const auto resource = at<1>(state.sh, 0x8b);
        const auto topology = at<1>(state.uc, 0x242);
        const auto offset = at<1>(state.uc, 0x24a);
        const auto instance_base = at<1>(state.uc, 0x24b);
        if (!primitive || !resource || !topology || !offset ||
            (topology->front() != 4 && topology->front() != 6) ||
            (instance_base && instance_base->front()) || offset->front() > INT32_MAX) return;
        const Word r = resource->front();
        const Word words = ((r >> 1) & 31) | ((r >> 22) & 32);
        const auto stages = at<1>(state.cx,0x2d5);
        const auto layout = layouts.find(*primitive);
        const auto entry = mesh_entries.find(*primitive);
        const bool mesh = entry != mesh_entries.end() && stages &&
            (stages->front() & 0x20) && !(stages->front() & ~0x0047ec30u) && !(r>>28);
        if (!mesh && layout == layouts.end()) return;
        const auto vertices = uint64_t(count) * state.instances;
        if (!vertices || vertices > index_budget) throw gpu::Error{"capture_index_limit",0};
        index_budget -= vertices;
        if (words > 32 || !gpu::generic_draw_range(count,offset->front())) return;
        if (mesh) mesh_reads(state,words,entry->second,gpu::MeshReadPolicy::automatic);
        if (layout == layouts.end()) return;
        const std::array<Word,2> endpoints{offset->front(),offset->front()+count-1};
        declared_fetch(state,layout->second,words,Words(endpoints).first(count == 1 ? 1 : 2));
    }

    void indices(const Registers& state, Address base, Word first, Word count, bool direct = false) {
        if (!count) return;
        if (state.index_type > 2) { missing(base, 1); return; }
        const Address width = std::array{2u, 4u, 1u}[state.index_type];
        if (!base || base > UINT64_MAX - first * width) { missing(base, 1); return; }
        if (direct) program(state, 0xc8);
        auto bytes = fetch(base + first * width, count * width);
        // Indirect packet bounds do not establish a draw. Follow attribute
        // references only for a registered primitive and a direct triangle list.
        if (!direct || base % width || count % 3 || bytes.size() != count * width) return;
        auto primitive = at<2>(state.sh, 0xc8);
        auto resource = at<1>(state.sh, 0x8b);
        auto topology = at<1>(state.uc, 0x242);
        auto offset = at<1>(state.uc, 0x24a);
        auto user = at<8>(state.sh, 0x8c);
        if (!primitive || !resource || !topology || topology->front() != 4 || !offset ||
            !verified_primitives.contains(*primitive)) return;
        const Word r = resource->front();
        const auto words = ((r >> 1) & 31) | ((r >> 22) & 32);
        const auto layout = layouts.find(*primitive);
        const auto stages = at<1>(state.cx,0x2d5);
        const auto entry = mesh_entries.find(*primitive);
        const bool mesh = entry != mesh_entries.end() && stages && (stages->front() & 0x20) &&
            !(stages->front() & ~0x0047ec30u) && !(r>>28) && width >= 2;
        if (words > 32 || (!mesh && layout == layouts.end() && (words != 8 || !user))) return;
        const auto vertices = uint64_t(count) * state.instances;
        if (!vertices || vertices > index_budget) throw gpu::Error{"capture_index_limit", 0, base, bytes.size()};
        index_budget -= vertices;
        try {
            const auto effective = gpu::effective_indices(bytes, Word(width), offset->front());
            if (mesh) {
                if (bytes.size()%4) fetch(base + first*width, (bytes.size()+3)&~size_t{3});
                mesh_reads(state,words,entry->second,gpu::MeshReadPolicy::indexed);
                if (layout == layouts.end()) return;
            }
            if (layout != layouts.end()) {
                if (layout->second.semantics.empty()) return;
                declared_fetch(state,layout->second,words,effective);
                return;
            }
            gpu::resolve_indexed_attributes(*user, effective,
                [&](Address a, size_t n) { return fetch(a, n); }, gpu::AttributeMetadata::scoped_padding);
        } catch (const gpu::Error& e) {
            // Other vertex layouts remain raw. Propagate capture budget errors.
            const std::string_view reason(e.reason);
            if (reason == "index_overflow") return;
            if (!reason.starts_with("invalid_attribute_") && reason != "missing_range" &&
                reason != "buffer_overflow") throw;
        }
    }

    // Pinned AnyPS5 7251c7a8 libSceAgcDriver/Execution/src/Pm4.cpp,
    // writeRegister, ResolveDraw, ReadIndirectRegisters and Execute.
    void packet(Words p, Registers& state, std::span<const uint8_t> table, bool automatic) {
        const auto op = (p[0] >> 8) & 255;
        const size_t n = p.size();
        auto addr = [&](size_t at) { return pointer(p.subspan(at)); };
        auto write = [&](Word slot, Word value) {
            if (slot >= 0x400) return;
            if (op == 0x69 || op == 0x9f) state.cx[slot] = value;
            else if (op == 0x76 || op == 0x63) state.sh[slot] = value;
            else {
                state.uc[slot] = value;
                if (slot == 0x243) state.index_type = value & 3;
            }
        };
        // The paired pass reads a texture, writes a linear target and
        // stores back to the same texture. Its owner verifies those live
        // ranges in order, outside the immutable display input set.
        if (feedback_draw && p.data() == submission.commands.words.data() + feedback_draw) {
            program(state, 8);
            program(state, 0xc8);
            return;
        }
        if (feedback_copy && p.data() == submission.commands.words.data() + feedback_copy) {
            program(state, 0x20c);
            return;
        }
        switch (op) {
        case 0x20:
            // AnyPS5 Pm4.cpp PredicationBytes. Observe the operand even
            // when preceding GPU stores could still change its value.
            if (n == 4 && !(p[1] & ~0x71100u) && !(p[2] & 15)) {
                const auto op = (p[1] >> 16) & 7;
                if (op == 1 || op == 3 || op == 4)
                    fetch(addr(2), op == 1 ? 16 * 16 : op == 3 ? 8 : 4);
            }
            break;
        case 0x22:
            if (n == 5 && !(p[1] & 3)) fetch(addr(1), 4);
            break;
        case 0x63: case 0x64: case 0x9f:
            for (size_t i = 0; i < table.size(); i += 8) {
                Word pair[2];
                std::memcpy(pair, table.data() + i, 8);
                write(pair[0], pair[1]);
            }
            break;
        case 0x69: case 0x76: case 0x79: case 0x7a:
            // Pm4.cpp validates these two singleton indexed UC selectors.
            // Other banks must not be mistaken for a low register offset.
            if (op == 0x7a && n == 3 && (p[1] == 0x20000243u || p[1] == 0x10000242u))
                write(p[1] & 0xffff, p[2]);
            else if (p[1] < 0x400)
                for (size_t i = 2; i < n; ++i) write(p[1] + i - 2, p[i]);
            break;
        case 0x10: case 0x12:
            if (op == 0x10) {
                const auto custom = (p[0] >> 2) & 0x3f;
                if (p[0] == 0xc004105c && display && p[1] == display->handle &&
                    p[2] < display->addresses.size()) {
                    display->validate();
                    const Address base = display->addresses[p[2]];
                    const Word pitch = display->pitch ? display->pitch : display->width;
                    fetch(base, display->mode ? Address(pitch) * display->height * 4 :
                          gpu::rgba_tiles(base, display->width, display->height).size);
                }
                if (custom == 9) state = {};
                if (custom != 0x1a) break;
            }
            // Only the actual queue paths own a context stack. The
            // diagnostic root-write mask starts empty for every submission.
            if (observe && &state != root_writes.get() &&
                (p[1] > 3 || (p[1] == 2 && !state.saved) ||
                 ((p[1] == 1 || p[1] == 3) && state.saved)))
                throw gpu::Error{"invalid_history_context",0};
            if (p[1] == 1 || p[1] == 3) state.saved = state.cx;
            if (p[1] == 0 || p[1] == 3) state.cx.clear();
            if (p[1] == 2 && state.saved) { state.cx = std::move(*state.saved); state.saved.reset(); }
            break;
        case 0x11:
            if (n == 4) ((p[0] & 2) ? state.dispatch_base : state.draw_base) = addr(2);
            break;
        case 0x13: state.index_count = p[1]; break;
        case 0x2f: state.instances = p[0] == 0xc0002f00 ? p[1] : 0; break;
        case 0x26: if (n == 3) state.index_base = addr(1); break;
        case 0x2a: state.index_type = p[1]; break;
        case 0x91:
            if (n == 4 && !(p[1] & 15) && p[3] <= 65535 && addr(1) <= UINT64_MAX - p[3]*16) {
                auto raw = fetch(addr(1) + p[3]*16, 16);
                if (!raw.empty()) {
                    std::array<Word,4> attrs;
                    std::memcpy(attrs.data(), raw.data(), 16);
                    state.index_base = pointer(attrs);
                    state.index_count = attrs[2];
                    state.index_type = attrs[3];
                }
            }
            break;
        case 0x27:
            if (n == 6) indices(state, addr(2), 0, p[4], true);
            bindings(state, false, 0, true);
            break;
        case 0x35:
            if (n == 5) indices(state, state.index_base, p[2], p[3], true);
            bindings(state, false, 0, true);
            break;
        case 0x2d:
            bindings(state, false, p[1], automatic);
            if (automatic) automatic_attributes(state,p[1]);
            break;
        case 0x24: case 0x25: case 0x2c: case 0x38: {
            const bool indexed = op == 0x25 || op == 0x38;
            const bool multi = op == 0x2c || op == 0x38;
            if (multi && n < 9) break;
            const auto count = multi ? p[5] : 1;
            const Address size = indexed ? 20 : 16;
            if (multi && (p[4] & (1u << 30))) fetch(addr(6), 4);
            if (count && state.draw_base && state.draw_base <= UINT64_MAX - p[1])
                fetch(state.draw_base + p[1], size + Address(count - 1) * (multi ? p[8] : 0));
            if (indexed) indices(state, state.index_base, 0, state.index_count);
            bindings(state, false, 0, indexed);
            break;
        }
        case 0x16:
            if (state.dispatch_base && state.dispatch_base <= UINT64_MAX - p[1])
                fetch(state.dispatch_base + p[1], 12);
            [[fallthrough]];
        case 0x15: bindings(state, true); break;
        case 0x3c: case 0x93:
            if (n >= 4 && (p[1] & 16)) fetch(addr(2), op == 0x93 ? 8 : 4);
            break;
        case 0x49:
            if (!indexed_inputs && n == 8 && addr(3) && (p[2] >> 29)) fetch(addr(3), (p[2] >> 29) == 1 ? 4 : 8);
            break;
        case 0x46:
            if (n == 4 && addr(2)) fetch(addr(2), (p[1] & 63) == 0x39 ? 248 : 8);
            break;
        case 0x37:
            if (n >= 5 && (p[1] & 0xf00)) fetch(addr(2), (p[1] & 0x10000) ? 4 : 4*(n-4));
            break;
        case 0x40:
            if (n == 6) {
                auto src = ((p[1] & 15) << 1) | ((p[1] >> 30) & 1);
                auto dst = ((p[1] >> 8) & 15) << 1;
                auto bytes = p[1] & 0x10000 ? 8 : 4;
                if (src == 2 || src == 4 || src == 5) fetch(addr(2), bytes);
                if (dst == 2 || dst == 4 || dst == 10) fetch(addr(4), bytes);
            }
            break;
        case 0x50:
            if (n == 7) {
                auto src = ((p[1] >> 29) & 3) | ((p[6] >> 24) & 4) | ((p[6] >> 25) & 8);
                auto dst = ((p[1] >> 20) & 3) | ((p[6] >> 25) & 4) | ((p[6] >> 26) & 8);
                auto bytes = p[6] & 0x3ffffff;
                if (src == 0 || src == 3) fetch(addr(2), bytes);
                if (dst == 0 || dst == 3) fetch(addr(4), bytes);
            }
            break;
        }
    }

    // Keep both outcomes until later register writes make them identical.
    // No decision about the predicate can be made from pre-submit memory.
    static void coalesce(Paths& paths) {
        for (auto it = paths.begin(); it != paths.end(); ++it)
            paths.erase(std::remove(std::next(it), paths.end(), *it), paths.end());
    }

    void indirect(Address base, size_t bytes, bool predicated, Paths& paths) {
        if (!bytes || (base & 3) || bytes > indirect_budget ||
            active_buffers.size() >= 8 || active_buffers.contains(base)) {
            missing(base, bytes ? bytes : 4);
            return;
        }
        indirect_budget -= bytes;
        const auto raw = fetch(base, bytes);
        if (raw.empty()) return;
        // Nested reads may merge or replace the original backing.
        std::vector<Word> nested(bytes / 4);
        std::memcpy(nested.data(), raw.data(), bytes);
        active_buffers.insert(base);
        if (predicated) {
            coalesce(paths);
            for (const auto& path : paths) {
                const size_t cost = 1 + path.sh.size() + path.cx.size() + path.uc.size() +
                                    (path.saved ? path.saved->size() : 0);
                if (cost > fork_budget) throw gpu::Error{"capture_predication_limit", 0, base, bytes};
                fork_budget -= cost;
            }
            auto taken = paths;
            scan(nested, taken);
            for (auto& path : taken) {
                if (std::ranges::find(paths, path) != paths.end()) continue;
                if (paths.size() == ScopedResourceState::max_paths)
                    throw gpu::Error{"capture_predication_limit", 0, base, bytes};
                paths.push_back(std::move(path));
            }
        } else scan(nested, paths);
        active_buffers.erase(base);
    }

    void scan(Words words, Paths& paths) {
        const size_t segment_size = words.size();
        size_t guarded_end = 0;
        size_t automatic_offset = SIZE_MAX;
        while (!words.empty()) {
            if (words.front() == 0x80000000 || words.front() == 0xffff1000) {
                words = words.subspan(1);
                continue;
            }
            const auto length = 2 + ((words.front() >> 16) & 0x3fff);
            if ((words.front() >> 30) != 3 || length > words.size()) {
                if (observe) throw gpu::Error{"incomplete_history_packet", 0};
                break;
            }
            const auto p = words.first(length);
            const auto op = (p[0] >> 8) & 255;
            const auto cursor = segment_size - words.size();
            // Match only from a packet boundary in this physical command
            // buffer. A standalone DRAW_INDEX_AUTO retains its original path.
            if (op == 0x2f) {
                const auto draw = gpu::decode_queue_draw_packet(words);
                if (draw && draw->automatic) automatic_offset = cursor + draw->draw_offset;
            }
            const bool automatic = cursor == automatic_offset;
            const bool table_write = op == 0x63 || op == 0x64 || op == 0x9f;
            if (observe) {
                // Only follow command buffers and register tables. Do not
                // collect draw, dispatch, index, texture or sync payloads.
                if (op == 0x22 || op == 0x33 || (op != 0x3f && (p[0] & 1)))
                    throw gpu::Error{"unsupported_history_predicate", 0};
                if (active_buffers.empty() && (op == 0x35 || op == 0x27 || automatic))
                    observe(p.data() - submission.commands.words.data(), paths, *root_writes);
                if (!(table_write || op == 0x3f || op == 0x69 || op == 0x76 ||
                      op == 0x79 || op == 0x7a || op == 0x10 || op == 0x12)) {
                    words = words.subspan(length);
                    continue;
                }
            }
            // Pinned Submission.cpp copySegment only discards the suffix
            // outside COND_EXEC. Capture cannot assume its predicate passes.
            if (op == 0x22) {
                if (length != 5 || p[4] > 0x3fff || p[4] > words.size() - length)
                    throw gpu::Error{"invalid_conditional_extent", cursor};
                guarded_end = std::max(guarded_end, cursor + length + p[4]);
            }
            bool replaces_segment = false;
            if (op == 0x3f) {
                if (length == 14) {
                    const auto target = gpu::decode_conditional_indirect(p);
                    if (!target || cursor < guarded_end)
                        throw gpu::Error{"unsupported_conditional_indirect", cursor};
                    if (target->words) {
                        indirect(target->address, size_t(target->words) * 4, false, paths);
                        replaces_segment = true;
                    }
                } else if (length == 4) {
                    indirect(pointer(p.subspan(1)), (p[3] & 0xfffffu) * 4, p[0] & 1, paths);
                } else if (observe) throw gpu::Error{"incomplete_history_ib", 0};
            } else {
                // A table has one address and length regardless of the
                // register history. Charge and read it once per command.
                std::span<const uint8_t> table;
                if (table_write && length == 5 &&
                    p[3] == 0x80000000 && p[4] && p[4] <= 0x3fff && !(p[1] & 3)) {
                    const auto bytes = size_t(p[4]) * 8;
                    const auto base = pointer(p.subspan(1));
                    if (bytes > table_budget) throw gpu::Error{"capture_table_limit", 0, base, bytes};
                    table_budget -= bytes;
                    table = fetch(base, bytes, Source::register_table);
                }
                if (observe && table_write && table.empty() && (length != 5 || p[4]))
                    throw gpu::Error{"incomplete_history_table", 0};
                if (observe && active_buffers.empty()) packet(p, *root_writes, table, automatic);
                for (auto& state : paths) packet(p, state, table, automatic);
            }
            if (observe && !result.missing.empty()) throw gpu::Error{"incomplete_history_read", 0};
            if (replaces_segment) return;
            words = words.subspan(length);
        }
    }

public:
    Snapshotter(cpu::Engine& e, const services::ScopedMap& m, gpu::SubmissionCapture& s,
                const services::ScopedShader& sh, ScopedResourceState& saved, const gpu::OfflineDisplay* registration)
        : engine(e), mappings(m), submission(s), shaders(sh), queue(saved), display(registration) {}

    // Single-use observation. No resources are appended to the submission.
    // Keep a second bank of root writes so a missing local register can be
    // distinguished from an explicit zero or a write in a nested buffer.
    void observe_registers(RegisterObserver callback) && {
        root_writes = std::make_unique<Registers>();
        observe = std::move(callback);
        auto paths = queue.paths;
        scan(submission.commands.words, paths);
        coalesce(paths);
        queue.paths = std::move(paths);
    }

    CapturedResources copy_dependencies() {
        copy_inputs = true;
        return indexed_dependencies();
    }

    CapturedResources indexed_dependencies(size_t draw = 0, size_t dispatch = 0) {
        if (draw >= submission.commands.words.size() || dispatch >= submission.commands.words.size())
            throw std::runtime_error("invalid_feedback_offsets");
        feedback_draw = draw;
        feedback_copy = dispatch;
        // Preserve all reads, including an input that aliases a release label.
        // The write journal must reject such a label before publication.
        indexed_inputs = true;
        return capture();
    }

    CapturedResources capture() {
        static_assert(std::endian::native == std::endian::little);
        auto available = gpu::max_submission_bytes - gpu::encode_submission(submission).size();
        // A failed observation (including excessive branching) must not
        // leave a partially updated queue for the next submission.
        auto paths = queue.paths;
        scan(submission.commands.words, paths);
        coalesce(paths);
        for (auto& [address, bytes] : data) {
            // A PS5S v1 resource descriptor is an address plus a byte count.
            auto size = bytes.size() + 12;
            if (size <= available && submission.resources.size() < gpu::max_submission_resources) {
                submission.resources.push_back({address, std::move(bytes)});
                available -= size;
            } else result.overflow.push_back({address, std::move(bytes)});
        }
        queue.paths = std::move(paths);
        return std::move(result);
    }
};
}

inline CapturedResources capture_resources(cpu::Engine& engine, const services::ScopedMap& mappings,
                                          gpu::SubmissionCapture& capture, const services::ScopedShader& shaders,
                                          ScopedResourceState* inherited = nullptr,
                                          const gpu::OfflineDisplay* display = nullptr) {
    ScopedResourceState local;
    return resource_detail::Snapshotter(engine, mappings, capture, shaders, inherited ? *inherited : local, display).capture();
}
}
