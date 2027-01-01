#pragma once
#include "scoped_vertex_matrix.hpp"
#include "scoped_empty_fetch.hpp"
#include "scoped_graphics_sync.hpp"
#include "scoped_delayed_grid.hpp"
#include "scoped_block_move.hpp"
#include "scoped_indexed_segments.hpp"
#include <functional>
#include "../gpu/scoped_mip.hpp"
#include "scoped_feedback_layout.hpp"
#include "../gpu/offline_display.hpp"
#include "gpu/submission.hpp"
#include "scoped_indexed_array.hpp"
#include "gpu/buffer_view.hpp"
#include "runtime/agc_submission.hpp"
#include "scoped_extra_inputs.hpp"
#include "scoped_copy_extent.hpp"
#include "gpu/dcc_sample.hpp"
#include "gpu/scalar_views.hpp"
#include "gpu/indexed_attributes.hpp"
#include "gpu/indexed_fetch.hpp"
#include "gpu/indexed_bgra.hpp"
#include <string_view>
#include "gpu/tiled.hpp"
#include "gpu/vertex_range.hpp"
#include "services/scoped_map.hpp"
#include "services/scoped_shader.hpp"

#include <compare>
#include <cstring>
#include <map>
#include <set>

namespace ps5::runtime::live_profile {
struct CapturedResources {
    std::vector<gpu::Resource> overflow;
    size_t logical_collisions{};
    std::vector<gpu::BufferRange> missing;
    const char* first_failure = "missing_indexed_dependency";
    std::vector<IndexedArrayUse> arrays;
    std::vector<IndexedArrayUse> rg16;
    std::optional<gpu::BufferRange> graphics_overflow;
    size_t first_offset{};
    std::optional<gpu::Word> first_operation;

    void require_complete() const {
        if (missing.empty()) return;
        const auto& range = missing.front();
        throw gpu::Error{first_failure,first_offset,range.address,range.bytes,"resource",first_operation};
    }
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

// One backing snapshot can serve multiple operands with different access
// requirements. Preserve exact extents and roles even on a cache hit.
struct IndexedOperand {
    enum class Source { mapping, shader_header, shader_code, register_table, vertex_input, split_matrix };
    uint64_t address;
    size_t bytes;
    Source source;
    auto operator<=>(const IndexedOperand&) const = default;
};

namespace resource_detail {
using gpu::Word;
using gpu::Address;
using Words = std::span<const Word>;

inline Address pointer(Words w) {
    return Address(w[0]) | (Address(w[1]) << 32);
}

using ShaderOwner = std::function<bool(Address,size_t,bool)>;

struct IndexedProvenance {
    Address descriptor;
    uint64_t generation;
    std::set<IndexedOperand> operands;
    const IndexedCommandChain* chain{};

    void record(IndexedOperand operand) {
        // Bound metadata independently of retained bytes. A large backing
        // can otherwise supply arbitrarily many different subranges.
        if (operands.size() == gpu::max_submission_words && !operands.contains(operand))
            throw gpu::Error{"indexed_operand_limit",0,operand.address,operand.bytes,"resource"};
        operands.insert(operand);
    }
};

class Snapshotter {
    IndexedProvenance* live{};
    cpu::Engine& engine;
    const services::ScopedMap& mappings;
    gpu::SubmissionCapture& submission;
    const services::ScopedShader& shaders;
    using Registers = ScopedResourceRegisters;
    using Paths = std::vector<Registers>;
    ScopedResourceState& queue;
    size_t fork_budget = 1u << 20; // aggregate register entries copied
    const gpu::OfflineDisplay* display;
    bool indexed_inputs = false;
    bool borrow_images = false;
    bool dispatch_inputs = false;
    // Starts of every non-dispatch operand, including cache hits. A later
    // overlapping read can change the backing start, so classify the final
    // disjoint regions only after all packets have been observed.
    std::set<Address> graphics_reads;
    std::set<std::pair<Address,size_t>> rg16_reads;
    bool copy_inputs = false;
    const services::ScopedVm* independent_vm{};
    const services::ScopedVm* display_vm{};
    size_t feedback_draw{}, feedback_copy{};
    gpu::TiledSurface feedback_texture{};
    CapturedResources result;
    size_t indirect_budget = 4ull << 20;
    std::set<Address> active_buffers;
    std::set<Address> split_reads;
    std::map<Address, std::vector<uint8_t>> data;
    std::set<std::pair<Address, size_t>> absent;
    using Pair = services::Shader::ProgramPair;
    ShaderOwner shader_owner;
    std::map<Pair,std::array<Word,2>> empty_fetches;
    std::set<Pair> programs, legacy_primitives;
    std::map<Pair, gpu::IndexedCaptureLayout> layouts;
    size_t index_budget = gpu::generic_vertex_budget;
    static constexpr size_t read_limit = 128ull << 20;
    size_t read_budget = read_limit;
    size_t table_budget = 1ull << 20;

    size_t root_offset{};
    void missing(Address base, size_t n) {
        if (!n || !absent.emplace(base, n).second) return;
        if (absent.size() > 4096) throw gpu::Error{"capture_dependency_limit", 0, base, n};
        if (result.missing.empty()) {
            result.first_offset = root_offset;
            result.first_operation = submission.commands.words.at(root_offset);
        }
        result.missing.push_back({base, n});
    }

    // Joining a display chain does not extend the physical root. PS5S
    // still requires disjoint serialized buffers, so retain any colliding
    // backing only in the live inventory. Independent compiler inputs must
    // remain self-contained and never use this projection.
    bool display_chain() const { return live && live->chain && display_vm; }

    // Requests can be repeated, nested or partially overlapping. Never
    // merge adjacent allocations. Never authorize a read from an address
    // alone, including references embedded in descriptor or index tables.
    using Source = IndexedOperand::Source;
    std::span<const uint8_t> fetch(Address base, size_t n, Source source = Source::mapping) {
        const auto bytes = snapshot(base,n,source);
        if (live && !bytes.empty()) {
            live->record({base,n,source});
            if (borrow_images && !dispatch_inputs) graphics_reads.insert(base);
        }
        return bytes;
    }

    std::span<const uint8_t> snapshot(Address base, size_t n, Source source) {
        constexpr Address end = 1ull << 48;
        // Keep an ordinary operand's miss even if a later table covers it.
        const bool split = source == Source::register_table || source == Source::vertex_input ||
                           source == Source::split_matrix;
        if (!n || (!split && absent.contains({base, n}))) return {};
        if (!base || base >= end || n > end - base) {
            missing(base, n);
            return {};
        }
        // Even cached shader metadata cannot establish list or vertex access.
        if (split && (!engine.gpu_readable(base, n) || !mappings.covers_virtual(base, n))) {
            missing(base, n);
            return {};
        }
        if (live) exclude_agc_descriptor(live->descriptor, base, n);
        if (live && live->chain && live->chain->overlaps(base,n))
            throw gpu::Error{"indexed_segment_input_alias",0,base,n,"resource"};
        auto first = data.upper_bound(base);
        if (first != data.begin()) {
            auto prev = std::prev(first);
            if (base - prev->first < prev->second.size()) first = prev;
        }
        if (first != data.end() && first->first <= base &&
            first->first + first->second.size() >= base + n) {
            // A nested WAIT or other ordinary operand still needs one owner.
            if (source == Source::mapping && split_reads.contains(first->first) &&
                !mappings.owns_virtual(base, n)) {
                missing(base, n);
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
            if (!live && lo >= buf->address && hi - buf->address <= buf->words.size() * 4)
                return {reinterpret_cast<const uint8_t*>(buf->words.data()) + (base - buf->address), n};
            if (buf == &submission.commands && display_chain()) {
                // Check the entire union as well as each individual read.
                if (live->chain->overlaps(lo,length))
                    throw gpu::Error{"indexed_segment_input_alias",root_offset,lo,length,"resource"};
                continue;
            }
            if (aliases(buf->address, buf->words.size() * 4)) {
                missing(base, n);
                return {};
            }
        }
        for (const auto& r : submission.resources) {
            if (lo >= r.address && hi - r.address <= r.bytes.size()) {
                // A previous capture can supply a split resource without
                // its local split_reads tag. Check the operand, not the
                // enclosing resource, so either owned subrange still works.
                if (source == Source::mapping && !mappings.owns_virtual(base,n)) {
                    missing(base,n);
                    return {};
                }
                return std::span(r.bytes).subspan(base - r.address, n);
            }
            if (aliases(r.address, r.bytes.size())) {
                missing(base, n);
                return {};
            }
        }
        const auto authorized = [&] {
            if (source == Source::shader_header || source == Source::shader_code) return length == n;
            // Only exact immutable lists and vertex payloads can span mappings.
            if (split && length == n) return true;
            return engine.gpu_readable(lo, length) && mappings.owns_virtual(lo, length);
        };
        if (length > read_budget || data.size() >= 4096 || !authorized()) {
            missing(base, n);
            return {};
        }
        read_budget -= length;
        std::vector<uint8_t> bytes(length);
        if (engine.memory().read(lo, bytes) != cpu::CopyResult::ok) {
            missing(base, n);
            return {};
        }
        for (auto it = first; it != last; ++it) split_reads.erase(it->first);
        data.erase(first, last);
        if (split && !mappings.owns_virtual(lo, length)) split_reads.insert(lo);
        auto it = data.emplace(lo, std::move(bytes)).first;
        return std::span(it->second).subspan(base-lo, n);
    }

    std::span<const uint8_t> matrix(Address address) {
        if (!display_vm || mappings.owns_virtual(address,64)) return fetch(address,64);
        const bool first = result.missing.empty();
        if (const auto error = vertex_matrix_error(engine,mappings,display_vm,address)) {
            if (first) result.first_failure = error;
            missing(address,64);
            return {};
        }
        auto bytes = fetch(address,64,Source::split_matrix);
        if (first && bytes.empty()) result.first_failure = "indexed_vertex_snapshot_failed";
        return bytes;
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

    static Pair program_pair(const Registers& state, Word slot) {
        const auto p = at<2>(state.sh,slot);
        return p ? Pair{slot,(*p)[0],slot+1,(*p)[1]} : Pair{};
    }

    const gpu::IndexedCaptureLayout* layout(const Registers& state, Word slot) const {
        const auto it = layouts.find(program_pair(state,slot));
        return it == layouts.end() ? nullptr : &it->second;
    }

    static Word user_count(const Registers& state, Word reg) {
        const auto r = at<1>(state.sh,reg);
        if (!r || r->front() >> 28) return 0;
        const Word n = ((r->front() >> 1) & 31) | ((r->front() >> 22) & 32);
        return n <= 32 ? n : 0;
    }

    void program(const Registers& state, Word slot) {
        const auto pair = at<2>(state.sh, slot);
        if (!pair) return;
        const auto entry = (pointer(*pair) & 0xffffffffffull) << 8;
        const auto key = program_pair(state,slot);
        if (!entry || !programs.insert(key).second) return;
        bool found = false;
        shaders.for_each_shader([&](const services::Shader::Record& r, size_t n, auto image) {
            const auto& regs = services::Shader::program_registers;
            if (r.type >= regs.size() || regs[r.type] != slot || entry < r.code || entry - r.code >= n)
                return;
            found = true;
            // Shader metadata may have been registered from the guest heap
            // or the image. Never follow pointers from a changed header.
            auto header = fetch(r.header, image.size(), Source::shader_header);
            if (!std::ranges::equal(header, image)) {
                missing(r.header, image.size());
                return;
            }
            if (!engine.gpu_readable(r.code, n)) missing(r.code, n);
            else if (fetch(r.code, n, Source::shader_code).size() == n && (slot == 0xc8 || slot == 8)) {
                // The snapshot above proves both registered extents. Reject
                // ambiguous registrations and mismatched HI flags.
                const auto verified = shaders.verified_program(engine.memory(),key,
                    [&](Address a, size_t bytes, bool code) {
                        return code ? a == r.code && bytes == n : a == r.header && bytes == image.size();
                    });
                if (!verified) return;
                gpu::Resource h{r.header,{image.begin(),image.end()}};
                if (auto l = gpu::indexed_capture_layout(h,slot,key[1],key[3]);
                    l && (!l->extended_words || independent_vm))
                    layouts.emplace(key,std::move(*l));
                else if (slot == 0xc8 && shader_owner && shader_owner(r.header,image.size(),false) &&
                         shader_owner(r.code,n,true) && gpu::program_detail::read_field(h,8,8)) {
                    if (auto controls = empty_primitive_fetch(h,key[1],key[3]))
                        empty_fetches.emplace(key,*controls);
                } else if (slot == 0xc8 && !gpu::program_detail::read_field(h,8,8))
                    legacy_primitives.insert(key);
            }
        });
        if (!found) missing(entry, 4);
    }

    void vertex_data(const Registers& state, Words vertices, Word count, Address descriptor = 0) {
        // Indexed/indirect draws have no contiguous vertex count. Keep
        // the full validated stream in that case, including unused records.
        auto first = at<1>(state.uc, 0x24a);
        gpu::BufferRange selected{};
        try {
            auto view = gpu::plan_vertex_range(vertices, count ? count : vertices[2],
                                               count && first ? first->front() : 0,
                                               gpu::FramePolicy::generic, descriptor);
            selected = {view.selected_address,view.selected_bytes};
        } catch (const gpu::Error&) {
            // The exact descriptor remains available for diagnostics.
            return;
        }
        // Alias and provenance failures are not unsupported vertex layouts.
        fetch(selected.address,selected.bytes);
    }

    // Only the independent pass binder can supply a packed DCC sample.
    // Check its entire declared pair before leaving either plane out of
    // PS5S. The binder still authenticates the compiled descriptors and
    // ScopedDccSamples reads both planes in order through the journal.
    bool ordered_dcc_sample(const Registers& state, const gpu::IndexedFetchLayout& pixel,
                            Word bound, std::span<const Word,8> image) {
        if (pixel.direct_images.count() != 1 || pixel.direct_samplers.count() != 1) return false;
        constexpr std::array<Word,4> linear_clamp{0x92,0xfff000,0x06500000,0};
        Word slot = 0;
        while (slot + 4 <= bound && !pixel.direct_samplers[slot]) slot += 4;
        if (slot + 4 > bound || at<4>(state.sh,0xc+slot) != linear_clamp) return false;

        gpu::DccSampleLayout layout;
        try { layout = gpu::dcc_sampled_layout(image); }
        catch (const gpu::Error&) { return false; }
        const auto [color,keys,width,height] = layout;
        const auto lo = std::min(color.address,keys.address);
        const auto hi = std::max(color.address+color.bytes,keys.address+keys.bytes);
        auto readable = [&](gpu::BufferRange plane, size_t alignment) {
            const auto [base,n] = plane;
            if (mappings.gpu_readable(engine,base,n)) return true;
            // A split must stay in one reservation with the other plane.
            // Count only disjoint, GPU-readable whole tiles of this plane.
            if (!independent_vm->contains(lo,hi-lo)) return false;
            size_t covered = 0;
            for (const auto& m : mappings.query_mappings()) {
                const auto start = std::max(base,m.address), end = std::min(base+n,m.address+m.size);
                if (start >= end) continue;
                if (start % alignment || end % alignment || !(m.protection & 0x10) ||
                    !engine.gpu_readable(start,end-start)) return false;
                covered += end-start;
            }
            return covered == n;
        };
        if (!readable(color,65536)) missing(color.address,color.bytes);
        if (!readable(keys,4096)) missing(keys.address,keys.bytes);
        return true;
    }

    // AnyPS5 7251c7a8 GuestTextureResource.cpp and TextureTiling.cpp:
    // kStandard256B uses 8x8 blocks for single-level RGBA8 and RGB10A2. This is a
    // capture extent only, separate from the 64 KiB renderer layout.
    void standard_256_image(Words image) {
        const Address base = (Address(image[0]) << 8) | (Address(image[1] & 255) << 40);
        const auto format = image[1] & ~0xc00000ffu;
        const bool supported = (format == (56u << 20) && image[3] == 0x90100fac) ||
                               (format == (130u << 20) && image[3] == 0x90100f2e) ||
                               (format == (50u << 20) && image[3] == 0xd0100fac);
        if (!supported || (image[2] & ~0x0fffcfffu) ||
            image[4] || image[5] != 0x700000 || image[6] || image[7]) {
            missing(base, 4);
            return;
        }
        const Word width = 1 + ((image[1] >> 30) | ((image[2] & 0xfff) << 2));
        const Word height = 1 + (image[2] >> 14);
        fetch(base, Address((width + 7) / 8) * ((height + 7) / 8) * 256);
    }

    // GuestTextureResource.cpp, SW_LINEAR. Only dense, single-level rows.
    // PERF_MOD affects neither pitch nor allocation size.
    void dense_image(Words image) {
        const Address base = (Address(image[0]) << 8) | (Address(image[1] & 255) << 40);
        const Word format = image[1] & ~0xc00000ffu;
        const bool r8 = image[3] == 0x90000204;
        const bool supported = (format == (5u << 20) && r8) ||
                               (format == (27u << 20) && image[3] == 0x9000022c) ||
                               (format == (29u << 20) && image[3] == 0xd000022c) ||
                               (format == (22u << 20) && image[3] == 0xd0000204) ||
                               (format == (56u << 20) && image[3] == 0xd0000f2e);
        const Word width = 1 + (image[1] >> 30) + ((image[2] & 4095) << 2);
        const Word pitch = width * (r8 ? 1 : 4);
        if (!supported || pitch % 256 || (image[2] & ~0x0fffcfffu) ||
            image[4] || (image[5] & ~0x00700000u) || image[6] || image[7])
            missing(base, 4);
        else fetch(base, Address(pitch) * (1 + (image[2] >> 14)));
    }

    void linear_image(Words image) {
        // Same uncompressed single-level T# layout as gpu::resolve_image.
        const Address base = (Address(image[0]) << 8) | (Address(image[1] & 255) << 40);
        const Word width = 1 + ((image[1] >> 30) | ((image[2] & 0xfff) << 2));
        const Word height = 1 + ((image[2] >> 14) & 0x3fff);
        const Word pitch = image[4] ? image[4] + 1 : width;
        if ((image[1] & ~0xc00000ffu) != (56u << 20) || (image[2] & ~0x0fffcfffu) != (1u << 31) ||
            image[4] > 0x3fff || image[5] || image[6] || image[7] || pitch < width || pitch % 64)
            missing(base, 4);
        else fetch(base, Address(pitch)*height*4);
    }

    // AnyPS5 TextureTiling.cpp, DescribeSurface and ComputeThickLayout.
    // Only the byte extent is inferred. Selectors do not change allocation
    // size, and capturing a view does not imply renderer format support.
    void storage_image(Words image) {
        const Address base = (Address(image[0]) << 8) | (Address(image[1] & 255) << 40);
        const Word width = 1 + ((image[1] >> 30) | ((image[2] & 0xfff) << 2));
        const Word height = 1 + ((image[2] >> 14) & 0x3fff);
        const Word format = (image[1] >> 20) & 511;
        const Word control = image[3] & ~0xfffu;
        if ((image[1] & ~0xdff000ffu) || (image[2] & ~0x0fffcfffu) ||
            image[4] > 0x1fff || image[5] != 0x700000 || image[6] || image[7]) {
            missing(base, 4);
            return;
        }
        const Address layers = image[4] + 1;
        if (control == 0xa0000000 && format == 60) {
            fetch(base, Address((width + 63) & ~63u) * height * 4 * layers);
            return;
        }
        Word tile_width = 128, tile_height = 128;
        if (format == 5) tile_width = tile_height = 256;
        else if (format == 71) tile_height = 64;
        else if (format != 20 && format != 56 && format != 60) {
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

    // Restrict pointer chasing to the same descriptor encodings consumed by
    // the generic GPU views. A random scalar pair is not a guest allocation.
    void bindings(const Registers& state, bool compute, Word count = 0, bool indexed = false,
                  size_t draw = 0) {
        for (Word slot : services::Shader::program_registers)
            if (slot && (slot == 0x20c) == compute) program(state, slot);
        const auto resource = at<1>(state.sh, 0x213);
        if (compute && (copy_inputs || (indexed_inputs && resource && resource->front() == copy_resource2))) {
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
        // DRAW_INDEX_AUTO can inherit descriptors and legacy pointers from
        // earlier draws. Only an authenticated zero-input stage makes the
        // entire primitive bank inactive. Recheck controls on every path.
        const auto empty = empty_fetches.find(program_pair(state,0xc8));
        const bool inactive = !compute && !indexed && empty != empty_fetches.end() &&
                              at<2>(state.sh,0x8a) == empty->second;
        const auto primitive = indexed ? layout(state,0xc8) : nullptr;
        const auto vertex = primitive ? &primitive->direct : nullptr;
        const auto pixel = indexed ? layout(state,8) : nullptr;
        auto scan_bank = [&](Word bank, const Registers::Bank& words,
                             const gpu::IndexedFetchLayout* declared, Word bound) {
            for (Word i = 0; i + 4 <= bound; i += 4) {
                if (declared && !declared->direct_buffers[i] && !declared->direct_images[i]) continue;
                const auto desc = at<4>(words, bank + i);
                if (!desc) continue;
                auto& d = *desc;
                const auto stride = d[1] >> 16;
                const auto address = pointer(d) & 0xffffffffffffull;
                auto image_words = [&] {
                    return i + 8 <= bound && (!declared || declared->direct_images[i])
                        ? at<8>(words, bank + i) : std::nullopt;
                };
                // Display draws consume exactly one four-column matrix at
                // the head of the eight-word vertex user bank. A matching
                // scalar pattern in an unrelated bank grants no access.
                if (display_vm && indexed && bank == 0x8c && !i && stride == 16 &&
                    d[2] == 4 && d[3] == 0x4dfac && at<1>(state.sh,0x8b) == std::array{0x30010u} &&
                    ((vertex && vertex->direct_buffers[0] && vertex->buffers == 4 && vertex->attributes == 6) ||
                     legacy_primitives.contains(program_pair(state,0xc8)))) {
                    matrix(address);
                    continue;
                }
                if (declared && declared->direct_buffers[i]) {
                    const bool typed = gpu::indexed_typed_storage(vertex && bank == 0x8c,stride,d[3]);
                    if (typed && d[2]) {
                        const size_t bytes = size_t(stride)*d[2];
                        if (address % 4) missing(address,bytes);
                        else if (vertex && bank == 0x8c) fetch(address,bytes,Source::vertex_input);
                        else if (mappings.gpu_readable(engine,address,bytes)) fetch(address,bytes);
                        else missing(address,bytes);
                        continue;
                    }
                }
                // Only a declared indirect image can use both immutable
                // snapshots. A direct DCC sample still needs its ordered owner.
                if (indexed_inputs && indexed && independent_vm && bank==0xc && pixel &&
                    declared==&pixel->extended && declared->direct_images[i] && &words!=&state.sh &&
                    d[3]==0x91b00fac && (d[1]&~0xc00000ffu)==(50u<<20)) {
                    const auto image=image_words();
                    if (!image) throw gpu::Error{"invalid_indexed_extended_bank",draw};
                    const auto layout=gpu::dcc_sampled_layout(*image);
                    for (const auto& plane:{layout.color,layout.keys}) {
                        const auto [base,bytes]=plane;
                        if (bytes>read_limit)
                            throw gpu::Error{"indexed_sample_budget",draw,base,bytes,"resource"};
                        if (mappings.gpu_readable(engine,base,bytes)) fetch(base,bytes);
                        else missing(base,bytes);
                    }
                    continue;
                }
                // Capture only declared pixel inputs. Unknown controls
                // continue through the ordinary descriptor checks below.
                if (indexed_inputs && indexed && bank==0xc && declared && declared->direct_images[i] &&
                    ((d[3]==0xd0900fac && (d[1]&~0xc00000ffu)==(50u<<20)) ||
                     (d[3]==0x90500204 && (d[1]&~0xc00000ffu)==(1u<<20)))) {
                    const auto image=image_words();
                    if (!image) throw gpu::Error{"invalid_indexed_standard_input",draw};
                    const auto [base,bytes]=gpu::indexed_standard_input(*image,draw).plane;
                    // Only the paused independent executor has a journal
                    // consumer for a complete, mapped direct array. Other
                    // captures still need a self-contained snapshot.
                    if (borrow_images && &words==&state.sh && (*image)[3]==0xd0900fac) {
                        if (!mappings.gpu_readable(engine,base,bytes))
                            throw gpu::Error{"unreadable_indexed_array",draw,base,bytes,"resource"};
                        result.arrays.push_back({draw,i,*image});
                        continue;
                    }
                    // A dynamic index can reach any layer. Never substitute
                    // slice zero or expand the submission snapshot budget.
                    if (bytes>read_limit)
                        throw gpu::Error{"indexed_sample_array_budget",draw,base,bytes,"resource"};
                    fetch(base,bytes);
                    continue;
                }
                if (declared && declared->direct_images[i] && d[3] == 0x90900f2e) {
                    if (auto image = image_words()) {
                        if (const auto layout = gpu::indexed_bgra_layout(*image)) {
                            const auto [base,bytes] = layout->color;
                            if (mappings.gpu_readable(engine,base,bytes)) fetch(base,bytes);
                            else missing(base,bytes);
                        } else missing((Address(d[0]) << 8) | (Address(d[1] & 255) << 40),4);
                    }
                    continue;
                }
                if (declared && declared->direct_images[i] && (d[3] >> 28) < 9) continue;
                if (compute && resource && d[2] &&
                    ((d[3] == 0x5204 && (stride == 4 || stride == 16)) ||
                     (d[3] == 0x14204 && stride == 256))) {
                    fetch(address, size_t(stride) * d[2]);
                } else if (((d[3] == 0x14204 || d[3] == 0x14004) && stride == 4) ||
                    (d[3] == 0x5004 && stride == 1)) {
                    fetch(address, size_t(stride) * d[2]);
                } else if (d[3] == 0xd0100fac || d[3] == 0x90100fac || d[3] == 0x90100f2e) {
                    if (auto image = image_words()) standard_256_image(*image);
                    i += 4;
                } else if (d[3] == 0xd0000f2e || d[3] == 0xd000022c || d[3] == 0xd0000204 ||
                           (compute && !i && (d[3] == 0x9000022c || (resource && d[3] == 0x90000204)))) {
                    if (auto image = image_words()) dense_image(*image);
                    i += 4;
                } else if (d[3] >> 28 == 13 || d[3] >> 28 == 10) {
                    if (auto image = image_words()) storage_image(*image);
                    i += 4;
                } else if (d[3] == 0x0004dfac && stride == 32 && bank == 0x4c) {
                    if (auto pair = image_words()) vertex_data(state, *pair, count);
                } else if ((d[3] == 0x90990f2e || d[3] == 0x90970f2e) && bank == 0xc && !i) {
                    if (auto image = image_words()) {
                        const auto bytes = gpu::scoped_mip_allocation(*image);
                        if (bytes) {
                            const auto base = Address(d[0]) << 8;
                            const auto skip = feedback_prefix(feedback_texture, base, bytes);
                            if (skip < bytes) fetch(base + skip, bytes - skip);
                        }
                    }
                    i += 4;
                } else if (d[3] == 0x90000fac) {
                    if (auto image = image_words()) linear_image(*image);
                } else if (d[3] == 0x01014fac) {
                    try {
                        auto b = gpu::describe_buffer(d, d[2]);
                        fetch(b.address, b.size);
                    } catch (const gpu::Error&) { missing(address, 4); }
                } else if ((d[3] == 0x0004dfac || d[3] == 0x0004bfac) && stride == 16 && d[2]) {
                    fetch(address, size_t(stride) * d[2]);
                } else if (auto image = image_words();
                           image && (d[3] == 0x91b00fac || d[3] == 0x91b0022c)) {
                    if (borrow_images && bank==0xc && declared && declared->direct_images[i] &&
                        &words==&state.sh && d[3]==0x91b0022c && ((d[1]>>20)&511)==29) {
                        const auto surface=feedback_surface(*image);
                        if (!mappings.gpu_readable(engine,surface.address,surface.size))
                            throw gpu::Error{"unreadable_indexed_rg16_sample",draw};
                        if (rg16_reads.emplace(surface.address,surface.size).second) {
                            if (surface.size>read_budget) throw gpu::Error{"indexed_rg16_sample_budget",draw};
                            read_budget-=surface.size;
                        }
                        result.rg16.push_back({draw,i,*image});
                        continue;
                    }
                    if (independent_vm && bank == 0xc && pixel && !pixel->extended_words &&
                        declared->direct_images[i] && (*image)[6] &&
                        ordered_dcc_sample(state,*declared,bound,*image)) continue;
                    try {
                        auto t = gpu::tiled_image_geometry(*image, gpu::TiledFormatPolicy::compiled);
                        fetch(t.address, t.size);
                    } catch (const gpu::Error&) { missing((address << 8) & 0xffffffffffffull, 4); }
                }
            }
        };
        for (Word bank : {0x0cu, 0x4cu, 0x8cu, 0x10cu, 0x240u}) {
            if ((bank == 0x240) != compute || (bank == 0x8c && inactive)) continue;
            // COMPUTE_PGM_RSRC2 limits live user SGPRs. A short launch
            // must not complete a descriptor with an inherited tail.
            const auto declared = bank == 0x8c ? vertex : bank == 0xc && pixel ? &pixel->direct : nullptr;
            const Word bound = declared ? user_count(state,bank-1) :
                               compute && resource ? (resource->front() >> 1) & 31 : 32;
            if (bank != 0xc || !pixel || !pixel->extended_words) {
                scan_bank(bank,state.sh,declared,bound);
                continue;
            }
            const auto slot = pixel->pointer_slot;
            const auto ptr = at<2>(state.sh,bank+slot);
            const size_t bytes = 4 * pixel->extended_words;
            if (!ptr || slot+2 > bound || !pointer(*ptr) || pointer(*ptr)%4 ||
                pointer(*ptr) > (Address{1}<<48)-bytes)
                throw gpu::Error{"invalid_indexed_extended_pointer",draw};
            for (Word i=0; i<32; i+=4) {
                if (declared->direct_images[i] && (i+8 > bound || !at<8>(state.sh,bank+i)))
                    throw gpu::Error{"invalid_indexed_extended_bank",draw};
                if ((declared->direct_buffers[i] || declared->direct_samplers[i]) &&
                    (i+4 > bound || !at<4>(state.sh,bank+i)))
                    throw gpu::Error{"invalid_indexed_extended_bank",draw};
            }
            scan_bank(bank,state.sh,declared,bound);
            const auto table = fetch(pointer(*ptr),bytes);
            if (table.empty()) continue; // fetch recorded the missing range
            // Materialize before walking any descriptors. A subsequent
            // fetch may replace the span containing the table itself.
            Registers::Bank extended;
            for (Word i=0; i<pixel->extended_words; ++i)
                std::memcpy(&extended[bank+i],table.data()+4*i,4);
            scan_bank(bank,extended,&pixel->extended,pixel->extended_words);
        }
        if (compute) return;
        // Legacy observation without a primitive program uses the old
        // two-descriptor stream. An indexed program must declare pointers.
        if (auto pair = at<2>(state.sh, 0x94);
            !inactive && (!indexed || (!state.sh.contains(0xc8) && !state.sh.contains(0x8b))) && pair && pointer(*pair)) {
            const auto address = pointer(*pair);
            auto raw = fetch(address, 32);
            if (!raw.empty()) {
                std::array<Word, 8> vertices;
                std::memcpy(vertices.data(), raw.data(), raw.size());
                vertex_data(state, vertices, count, address);
            }
            if (auto selectors = at<2>(state.sh, 0x96); selectors && pointer(*selectors))
                fetch(pointer(*selectors), 8);
        }
        if (indexed_inputs) return; // Display attachment and CMASK are journal outputs.
        depth_targets(state);
        for (Word i = 0; i < 8; ++i) {
            auto base = at<1>(state.cx, 0x318 + i*15);
            auto hi = at<1>(state.cx, 0x390 + i);
            auto info = at<1>(state.cx, 0x31c + i*15);
            auto dims = at<1>(state.cx, 0x3b0 + i);
            if (!base || !hi || !info || !dims || hi->front() > 255 || dims->front() >> 28) continue;
            Address target = (Address(base->front()) << 8) | (Address(hi->front()) << 40);
            if (!target || !info->front()) continue;
            const auto mode = at<1>(state.cx, 0x3b8 + i);
            const Word width = 1 + (dims->front() >> 14);
            const Word height = 1 + (dims->front() & 16383);
            if (mode && mode->front() == 0x09000000 && info->front() == 0x8028 && !(width % 64)) {
                fetch(target, Address(width)*height*4);
                continue;
            }
            // DecodeColorBuffer: linear BGRA8 or RG16_FLOAT, one slice,
            // no multisampling or compression, dense 256-byte pitch.
            if (mode && mode->front() == 0x4dc00000 &&
                (info->front() == 0x8828 || info->front() == 0x40714)) {
                const auto view = at<4>(state.cx, 0x31b + i*15);
                if (!view || (*view)[0] || (*view)[2] || (*view)[3] != 0x48 || width % 64)
                    missing(target, 4);
                else fetch(target, Address(width)*height*4);
                continue;
            }
            if (!mode || mode->front() != 0x4dc6c000) { missing(target, 4); continue; }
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
        if (!primitive || !resource || !topology || topology->front() != 4 || !offset) return;
        const auto primitive_layout = layout(state,0xc8);
        const auto declared = primitive_layout ? &primitive_layout->direct : nullptr;
        const auto bound = user_count(state,0x8b);
        if (declared) {
            if (declared->buffers+2 > bound || declared->attributes+2 > bound) return;
        } else if (!legacy_primitives.contains(program_pair(state,0xc8)) || !user || bound != 8) return;
        const auto vertices = uint64_t(count) * (declared ? state.instances : 1);
        if (!vertices || vertices > index_budget) throw gpu::Error{"capture_index_limit", 0, base, bytes.size()};
        index_budget -= vertices;
        std::vector<Word> effective(count);
        for (size_t i = 0; i < count; ++i) {
            std::memcpy(&effective[i], bytes.data() + i * width, width);
            if (effective[i] > UINT32_MAX - offset->front()) return;
            effective[i] += offset->front();
        }
        if (declared) {
            const auto buffers = at<2>(state.sh,0x8c+declared->buffers);
            const auto selectors = at<2>(state.sh,0x8c+declared->attributes);
            if (buffers && selectors)
                gpu::observe_indexed_fetch_streams(*declared,pointer(*buffers),pointer(*selectors),effective,state.instances,
                    [&](Address a, size_t n) {
                        if (!mappings.gpu_readable(engine,a,n)) {
                            missing(a,n);
                            return std::span<const uint8_t>{};
                        }
                        return fetch(a,n);
                    }, [&](Address a, size_t n) { return fetch(a,n,Source::vertex_input); });
            return;
        }
        try {
            gpu::resolve_indexed_attributes(*user, effective,
                [&](Address a, size_t n) { return fetch(a, n); }, gpu::AttributeMetadata::scoped_padding,
                [&](Address a) { return resource->front() == 0x30010 ? matrix(a) : fetch(a,64); });
        } catch (const gpu::Error& e) {
            // Other vertex layouts remain raw. Propagate capture budget errors.
            const std::string_view reason(e.reason);
            if (!reason.starts_with("invalid_attribute_") && reason != "missing_range" &&
                reason != "buffer_overflow") throw;
        }
    }

    // Pinned AnyPS5 7251c7a8 libSceAgcDriver/Execution/src/Pm4.cpp,
    // writeRegister, ResolveDraw, ReadIndirectRegisters and Execute.
    void packet(Words p, Registers& state, std::span<const uint8_t> table) {
        const auto op = (p[0] >> 8) & 255;
        const size_t n = p.size();
        auto addr = [&](size_t at) { return pointer(p.subspan(at)); };
        const auto packet_offset = active_buffers.empty() ? size_t(p.data()-submission.commands.words.data()) : 0;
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
            const auto pixel = at<8>(state.sh, 12);
            if (!pixel) throw std::runtime_error("missing_feedback_descriptor");
            feedback_texture = feedback_surface(*pixel);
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
                    display->contains(p[2])) {
                    display->validate();
                    fetch(display->address(p[2]), display->allocation_size());
                }
                if (custom == 9) state = {};
                if (custom != 0x1a) break;
            }
            if (p[1] == 1 || p[1] == 3) state.saved = state.cx;
            if (p[1] == 0 || p[1] == 3) state.cx.clear();
            if (p[1] == 2 && state.saved) { state.cx = std::move(*state.saved); state.saved.reset(); }
            break;
        case 0x11:
            if (n == 4) ((p[0] & 2) ? state.dispatch_base : state.draw_base) = addr(2);
            break;
        case 0x2f: state.instances = p[0] == 0xc0002f00 ? p[1] : 0; break;
        case 0x13: state.index_count = p[1]; break;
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
            bindings(state, false, 0, true, packet_offset);
            break;
        case 0x35:
            if (n == 5) indices(state, state.index_base, p[2], p[3], true);
            bindings(state, false, 0, true, packet_offset);
            break;
        case 0x2d: bindings(state, false, p[1]); break;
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
            bindings(state, false);
            break;
        }
        case 0x16:
            if (state.dispatch_base && state.dispatch_base <= UINT64_MAX - p[1])
                fetch(state.dispatch_base + p[1], 12);
            [[fallthrough]];
        case 0x15: {
            // Do not chase a float4 pointer in an unsupported compute ABI.
            // Missing controls in a partial snapshot are checked at bind time.
            if (indexed_inputs && !copy_inputs && active_buffers.empty()) {
                const auto control = at<1>(state.sh, 0x213);
                // A full bank may describe a block move or volume upload.
                // Snapshot only program evidence here. Resolve all buffer
                // ranges after authenticating the actual compute shader.
                if (op == 0x15 && control &&
                    (control->front() == block_move_resource2 || control->front() == 0xba0) &&
                    at<2>(state.sh,0x20c) && at<16>(state.sh,0x240)) {
                    dispatch_inputs = true;
                    program(state,0x20c);
                    dispatch_inputs = false;
                    break;
                }
                if (control && control->front() != copy_resource2 && control->front() != 0x90 &&
                    control->front() != 0xb98) {
                    const auto offset = size_t(p.data() - submission.commands.words.data());
                    throw gpu::Error{"unsupported_indexed_compute_layout",offset,0,0,"packet",p.front()};
                }
            }
            dispatch_inputs = op == 0x15;
            bindings(state, true);
            dispatch_inputs = false;
            break;
        }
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

    void indirect(Words p, Paths& paths) {
        if (p.size() != 4) return;
        const auto base = pointer(p.subspan(1));
        const size_t bytes = (p[3] & 0xfffffu) * 4;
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
        if (p[0] & 1) {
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

    // Only the captured command segments can supply scratch. A validated clear
    // and release supersede the original NOP dword before its tagged wait.
    // Keep scanning both UC tags and do not authorize any later use by address.
    size_t scratch_words(Words words) const {
        if (!live || !active_buffers.empty() || words.front() != 0xc0081000) return 0;
        const bool write = indexed_inputs && words.size() > 10 && words[10] == 0xc0033700;
        const auto count = write ? write_barrier_words : scoped_graphics_sync_words(words);
        if (words.size() < count) return 0;
        const auto& root = submission.commands;
        const auto offset = size_t(words.data() - root.words.data());
        try {
            const auto base = live->chain ? live->chain->address(offset,count) : root.address + offset*4;
            if (write) return indexed_write_label(words, base) ? count : 0;
            const auto steps = decode_scoped_graphics_sync(words.first(count),base);
            uint64_t released = 0;
            for (const auto& step : steps) {
                if (step.kind == SyncStep::release) released = step.value;
                if (step.kind == SyncStep::wait && released && (released & step.mask) == step.value)
                    return count;
            }
        } catch (const std::runtime_error&) {
            // Unproven operands still go through the ordinary alias checks.
        }
        return 0;
    }

    void scan(Words words, Paths& paths) {
        scoped_detail::IndexedRestores restores;
        size_t after_scratch = words.size();
        while (!words.empty()) {
            if (words.front() == 0x80000000 || words.front() == 0xffff1000) {
                words = words.subspan(1);
                continue;
            }
            const auto length = 2 + ((words.front() >> 16) & 0x3fff);
            if ((words.front() >> 30) != 3 || length > words.size()) break;
            // Record the requesting packet before resolving its table.
            // A nested failure remains anchored to the root indirect call.
            if (active_buffers.empty()) root_offset = words.data()-submission.commands.words.data();
            const auto p = words.first(length);
            const auto op = (p[0] >> 8) & 255;
            if (indexed_inputs && active_buffers.empty()) {
                const bool restoring = restores.contains(root_offset,words);
                if (p[0] == 0xc0036300 && !p[4] &&
                    !(restoring && scoped_detail::empty_sh_restore(p)))
                    throw gpu::Error{"invalid_indexed_table",root_offset};
            }
            if (words.size() <= after_scratch && op == 0x10)
                after_scratch = words.size() - scratch_words(words);
            if (words.size() > after_scratch && (op == 0x50 || op == 0x37 || op == 0x3c)) {
                words = words.subspan(length);
                continue;
            }
            if (op == 0x3f) {
                indirect(p, paths);
            } else {
                // A table has one address and length regardless of the
                // register history. Charge and read it once per command.
                std::span<const uint8_t> table;
                if ((op == 0x63 || op == 0x64 || op == 0x9f) && length == 5 &&
                    p[3] == 0x80000000 && p[4] && p[4] <= 0x3fff && !(p[1] & 3)) {
                    const auto bytes = size_t(p[4]) * 8;
                    const auto base = pointer(p.subspan(1));
                    if (bytes > table_budget) throw gpu::Error{"capture_table_limit", 0, base, bytes};
                    table_budget -= bytes;
                    table = fetch(base, bytes, Source::register_table);
                }
                for (auto& state : paths) packet(p, state, table);
            }
            words = words.subspan(length);
        }
    }

public:
    Snapshotter(cpu::Engine& e, const services::ScopedMap& m, gpu::SubmissionCapture& s,
                const services::ScopedShader& sh, ScopedResourceState& saved, const gpu::OfflineDisplay* registration,
                IndexedProvenance* provenance = nullptr, ShaderOwner owner = {})
        : live(provenance), engine(e), mappings(m), submission(s), shaders(sh), queue(saved), display(registration),
          shader_owner(std::move(owner)) {}

    CapturedResources copy_dependencies() {
        copy_inputs = true;
        return indexed_dependencies();
    }

    CapturedResources independent_dependencies(const services::ScopedVm& vm) {
        borrow_images = true;
        return indexed_dependencies(0,0,&vm);
    }

    CapturedResources display_dependencies(const services::ScopedVm& vm, size_t draw, size_t dispatch) {
        display_vm = &vm;
        return indexed_dependencies(draw,dispatch);
    }

    CapturedResources indexed_dependencies(size_t draw = 0, size_t dispatch = 0,
                                           const services::ScopedVm* independent = nullptr) {
        if (draw >= submission.commands.words.size() || dispatch >= submission.commands.words.size())
            throw std::runtime_error("invalid_feedback_offsets");
        feedback_draw = draw;
        feedback_copy = dispatch;
        if (!draw && !dispatch && !copy_inputs) independent_vm = independent;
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
        // Independent draw compilation replays every register table but
        // never executes a dispatch. Keep compute-only inputs in the same
        // checked live inventory without spending PS5S slots on them.
        // Preserve the ordinary projection when it already fits.
        bool project = false;
        if (live && borrow_images) {
            size_t total = 0;
            for (const auto& [address, bytes] : data) total += bytes.size() + 12;
            project = total > available || data.size() > gpu::max_submission_resources;
        }
        for (auto& [address, bytes] : data) {
            if (project) {
                const auto next = graphics_reads.lower_bound(address);
                if (next == graphics_reads.end() || *next-address >= bytes.size()) {
                    result.overflow.push_back({address,std::move(bytes)});
                    continue;
                }
            }
            // A PS5S v1 resource descriptor is an address plus a byte count.
            auto size = bytes.size() + 12;
            if (size <= available && submission.resources.size()+result.logical_collisions < gpu::max_submission_resources) {
                available -= size;
                const auto& cmd = submission.commands;
                if (display_chain() && address < cmd.address+cmd.words.size()*4 &&
                    cmd.address < address+bytes.size()) {
                    ++result.logical_collisions;
                    result.overflow.push_back({address,std::move(bytes)});
                } else submission.resources.push_back({address, std::move(bytes)});
            } else {
                if (project && !result.graphics_overflow)
                    result.graphics_overflow = gpu::BufferRange{address,bytes.size()};
                result.overflow.push_back({address, std::move(bytes)});
            }
        }
        queue.paths = std::move(paths);
        return std::move(result);
    }
};
}

// A paused, command-only AGC submission owns one snapshot of each input.
// PS5S remains a bounded diagnostic projection. Neither the projection nor
// the complete inventory establishes executable state or write authority.
class IndexedLiveInventory {
    std::optional<IndexedCommandChain> segments;
    gpu::SubmissionCapture frame;
    resource_detail::IndexedProvenance proof;
    CapturedResources extra;
    std::vector<gpu::Snapshot> views;
    bool independent_inputs{};

    IndexedLiveInventory(cpu::Engine& engine, const services::ScopedMap& mappings,
            const services::ScopedShader& shaders, const gpu::SubmissionCapture& root,
            uint64_t descriptor, const services::ScopedVm& vm, bool independent,
            size_t draw, size_t dispatch, resource_detail::ShaderOwner owner,
            std::optional<IndexedCommandChain> chain)
        : segments(std::move(chain)), frame(root), proof{descriptor,mappings.generation(),{}} {
        if (segments) {
            if (independent) (void)segments->independent_link();
            if (segments->root()!=root.commands || draw || dispatch)
                throw gpu::Error{"invalid_indexed_segment_root",0};
            segments->verify(engine,mappings,descriptor);
            proof.chain=&*segments;
            frame.commands=segments->commands();
        }
        ScopedResourceState fresh;
        resource_detail::Snapshotter scan(engine,mappings,frame,shaders,fresh,nullptr,&proof,std::move(owner));
        independent_inputs = independent;
        extra = independent ? scan.independent_dependencies(vm)
                                 : scan.display_dependencies(vm,draw,dispatch);
        extra.require_complete();
        if (mappings.generation() != proof.generation) throw gpu::Error{"stale_scoped_mapping",0};
        gpu::validate_submission(frame);
        // Snapshotter already charged every read and checked ownership
        // before splitting its disjoint map. Never join adjacent allocations.
        views.reserve(frame.resources.size() + extra.overflow.size());
        for (const auto* part : {&frame.resources, &extra.overflow})
            for (const auto& r : *part) views.push_back({r.address,r.bytes});
    }
public:
    // Views point into both owners. Keep their lifetimes and identity fixed.
    IndexedLiveInventory(const IndexedLiveInventory&) = delete;
    IndexedLiveInventory& operator=(const IndexedLiveInventory&) = delete;

    static IndexedLiveInventory capture(cpu::Engine& engine, const services::ScopedMap& mappings,
            const services::ScopedShader& shaders, const gpu::SubmissionCapture& root,
            uint64_t descriptor, const services::ScopedVm& vm, bool independent,
            size_t draw = 0, size_t dispatch = 0, resource_detail::ShaderOwner owner = {},
            std::optional<IndexedCommandChain> chain = {}) {
        if (root.origin != gpu::Origin::live || root.queue_id != 1 || !root.commands.address ||
            !root.resources.empty() || !root.vertex.words.empty() || !root.fragment.words.empty() ||
            (independent && (draw || dispatch)))
            throw gpu::Error{"invalid_indexed_inventory",0};
        // Validate size and freshness before copying or following any pointers.
        validate_agc_submission(engine,root,descriptor);
        return IndexedLiveInventory(engine,mappings,shaders,root,descriptor,vm,independent,draw,dispatch,
                                    std::move(owner),std::move(chain));
    }

    const gpu::SubmissionCapture& diagnostic() const & { return frame; }
    const CapturedResources& independent_graphics() const & {
        if (!independent_inputs) throw gpu::Error{"invalid_indexed_inventory",0};
        if (auto missing = extra.graphics_overflow)
            throw gpu::Error{"indexed_dependency_overflow",0,missing->address,missing->bytes,"resource"};
        return extra;
    }
    const CapturedResources& independent_graphics() const && = delete;
    std::span<const gpu::Snapshot> memory() const & { return views; }

    const IndexedCommandChain* chain() const { return proof.chain; }
    bool exceeds_projection_budget() const { return extra.overflow.size() > extra.logical_collisions; }
    uint64_t descriptor() const { return proof.descriptor; }
    uint64_t mapping_generation() const { return proof.generation; }
    const std::set<IndexedOperand>& operands() const & { return proof.operands; }
    const std::set<IndexedOperand>& operands() const && = delete;

    // Recheck permissions against the original operand, never a merged
    // backing. The journal must also compare bytes and verify registrations.
    void validate_owners(cpu::Engine& engine, const services::ScopedMap& mappings,
            const services::ScopedVm& vm, const resource_detail::ShaderOwner& owned) const {
        using Source = IndexedOperand::Source;
        if (mappings.generation() != proof.generation) throw gpu::Error{"stale_scoped_mapping",0};
        if (segments) segments->verify(engine,mappings,proof.descriptor);
        for (const auto& [address,bytes,source] : proof.operands) {
            bool ok = false;
            switch (source) {
            case Source::mapping:
                ok = mappings.gpu_readable(engine,address,bytes);
                break;
            case Source::register_table: case Source::vertex_input: {
                // ScopedMap forbids overlapping mappings. Count only the
                // readable portions, even when the operand spans owners.
                size_t covered = 0;
                for (const auto& m : mappings.query_mappings()) {
                    const auto lo = std::max(address,m.address);
                    const auto hi = std::min(address+bytes,m.address+m.size);
                    if (lo < hi && (m.protection & 0x10)) covered += hi-lo;
                }
                ok = covered == bytes && engine.gpu_readable(address,bytes);
                break;
            }
            case Source::split_matrix:
                ok = bytes == 64 && !vertex_matrix_error(engine,mappings,&vm,address);
                break;
            case Source::shader_header: case Source::shader_code:
                ok = owned && owned(address,bytes,source == Source::shader_code) &&
                     (source != Source::shader_code || engine.gpu_readable(address,bytes));
                break;
            }
            if (!ok) throw gpu::Error{"invalid_indexed_input_owner",0,address,bytes,"resource"};
        }
        if (mappings.generation() != proof.generation) throw gpu::Error{"stale_scoped_mapping",0};
    }

    std::span<const uint8_t> table(uint64_t address, size_t pairs) const & {
        if (!pairs || pairs > 0x3fff || !proof.operands.contains(
                {address,8*pairs,IndexedOperand::Source::register_table}))
            throw gpu::Error{"invalid_indexed_table",0,address,0,"resource"};
        return gpu::resource_range(address,8*pairs,views);
    }

    const gpu::SubmissionCapture& diagnostic() const && = delete;
    std::span<const gpu::Snapshot> memory() const && = delete;
    std::span<const uint8_t> table(uint64_t, size_t) const && = delete;

    // Recheck the same submission while paused, before consuming its inputs.
    // This does not replace shader verification or journal commit checks.
    void validate(cpu::Engine& engine) const {
        if (segments) segments->verify_bytes(engine);
        else validate_agc_submission(engine,frame,proof.descriptor);
        std::array<uint8_t,4096> scratch;
        for (const auto& [address,data] : views) {
            for (size_t at = 0; at < data.size();) {
                auto chunk = std::span(scratch).first(std::min(scratch.size(),data.size()-at));
                if (engine.memory().read(address+at,chunk) != cpu::CopyResult::ok ||
                    !std::ranges::equal(chunk,data.subspan(at,chunk.size())))
                    throw gpu::Error{"stale_indexed_dependency",0,address,data.size(),"resource"};
                at += chunk.size();
            }
        }
    }
};

inline CapturedResources capture_resources(cpu::Engine& engine, const services::ScopedMap& mappings,
                                          gpu::SubmissionCapture& capture, const services::ScopedShader& shaders,
                                          ScopedResourceState* inherited = nullptr,
                                          const gpu::OfflineDisplay* display = nullptr) {
    ScopedResourceState local;
    return resource_detail::Snapshotter(engine, mappings, capture, shaders, inherited ? *inherited : local, display).capture();
}
}
