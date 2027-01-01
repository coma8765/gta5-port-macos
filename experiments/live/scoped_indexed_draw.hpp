#pragma once
#include "scoped_context.hpp"
#include "../gpu/scoped_indexed.hpp"
#include "../gpu/shader_preparation.hpp"
#include "scoped_scissors.hpp"
#include "scoped_feedback_layout.hpp"
#include "scoped_graphics_user.hpp"

#include "gpu/draw_packet.hpp"
#include "gpu/video_slots.hpp"
#include "gpu/indexed_attributes.hpp"
#include "gpu/submission.hpp"
#include "gpu/shader/program_sections.hpp"
#include "gpu/tiled.hpp"
#include "scoped_indirect.hpp"
#include "scoped_indexed_child.hpp"
#include "scoped_indexed_plan.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <map>
#include <memory>
#include <span>
#include <stdexcept>
#include <vector>

namespace ps5::runtime::live_profile {

// Byte spans borrow the immutable submission. Indices are relative to the
// beginning of vertices, which may be an interior slice of a larger stream.
struct ScopedIndexedDraw {
    std::vector<uint32_t> indices;
    std::span<const uint8_t> vertices, vertex_uniform, fragment_uniform, texture;
    gpu::ShaderAllocation vertex, fragment;
    size_t offset{};
    uint64_t matrix_address{}, mask_address{};
    size_t mask_bytes{};
    std::span<const uint8_t> coverage{};
    gpu::ProgramRegisters programs{};
    uint32_t stream_id{};
};

namespace indexed_detail {
using Bytes = std::span<const uint8_t>;
using W = uint32_t;
using A = uint64_t;
using Bank = std::map<W,W>;

inline void require(bool condition) {
    if (!condition) throw std::runtime_error("unsupported_scoped_indexed_draw");
}

inline W get(const Bank& bank, W index) {
    const auto it = bank.find(index);
    require(it != bank.end());
    return it->second;
}

template<class T>
T load(Bytes bytes, size_t offset) {
    require(offset <= bytes.size() && sizeof(T) <= bytes.size() - offset);
    T result;
    std::memcpy(&result, bytes.data() + offset, sizeof(T));
    return result;
}

// ScopedShader registration permits variable-size primitive headers. Resolve
// the relocated sections and unique adjacent program pair within the exact
// header allocation. Code identity still requires an ISA decoder downstream.
inline gpu::ShaderAllocation program(const gpu::SubmissionCapture& capture, const Bank& sh,
                                     bool primitive, size_t offset) {
    const W lo = primitive ? 0xc8 : 8;
    const W low = get(sh, lo), high = get(sh, lo + 1);
    const A entry = (A(high & 255) << 40) | (A(low) << 8);
    require(entry != 0);
    std::optional<gpu::ShaderAllocation> result;
    for (const auto& resource : capture.resources) {
        const auto& [header, storage] = resource;
        const Bytes b = storage;
        if (b.size() < 96 || b[90] != (primitive ? 2 : 1) ||
            load<W>(b, 0) != 0x34333231 || load<W>(b, 4) != 0x18) continue;
        const auto base = load<A>(b, 16);
        const auto length = load<W>(b, 68);
        if (entry < base || entry - base >= length) continue;
        require(header && !(header % 8) && b.size() <= 65536 && load<W>(b, 64) == b.size());
        require(base && !(base % 256) && !(length % 4));
        gpu::check_resource_range(header, b.size());
        gpu::check_resource_range(base, length);
        require(!result && gpu::program_detail::relocated_program(
            resource, lo, low, high, gpu::program_detail::Sections::indexed));
        result.emplace(gpu::shader_allocation(capture, resource, base, length, entry, offset,
            primitive ? "invalid_indexed_vertex_code" : "invalid_indexed_fragment_code"));
    }
    if (!result) throw gpu::Error{primitive ? "missing_indexed_vertex_header" : "missing_indexed_fragment_header",
                                   offset, entry, 0, "resource"};
    return *result;
}
} // namespace indexed_detail

// Register snapshots are structural only. A renderer must prove the programs,
// input ranges, attachment layout and ownership before staging any result.
struct IndexedPassBindings {
    size_t draw{};
    gpu::DrawPacket index{};
    indexed_detail::Bank cx, sh, uc;
};

// Retain the state at the offscreen draw, before any later display
// program or user bank overwrites it. The caller verifies both programs.
struct OffscreenBindings {
    size_t draw{}, dispatch{};
    gpu::DrawPacket index{};
    indexed_detail::Bank cx, sh, uc;
    std::vector<uint8_t> sampled;

    gpu::TiledSurface producer() const {
        std::array<uint32_t,8> image;
        for (unsigned i = 0; i < image.size(); ++i) image[i] = indexed_detail::get(sh, 12+i);
        return feedback_surface(image);
    }
};

// Each batch is a window into one plan. Its first ordinal plus the local
// index selects plan.draws, including across register and index updates.
struct IndexedBindingBatch {
    size_t first_ordinal{};
    std::vector<IndexedPassBindings> passes;
};

struct MixedIndexedBindings {
    ScopedIndexedPlan plan;
    std::vector<IndexedBindingBatch> prefix, suffix;
    // ShaderAllocation borrows Resource objects. The inventory exposes
    // overflow as spans, so retain the exact registered shader allocations
    // separately. All remaining display spans borrow the live inventory.
    std::unique_ptr<const gpu::SubmissionCapture> programs;
    std::vector<ScopedIndexedDraw> display;
    indexed_detail::Bank final_sh;
};

namespace indexed_detail {
struct MixedReduction {
    const IndexedLiveInventory& inventory;
    MixedIndexedBindings& result;
    bool compile_display{};
    size_t ordinal{};
    size_t remaining = 1u << 20; // Aggregate register entries, like Snapshotter::fork_budget.

    void append(size_t offset, const gpu::DrawPacket& index, const Bank& cx, const Bank& sh, const Bank& uc) {
        const auto entries = cx.size() + sh.size() + uc.size();
        if (entries > remaining) throw gpu::Error{"indexed_binding_limit",offset};
        remaining -= entries;
        auto& batches = ordinal < result.plan.pre_wait_count ? result.prefix : result.suffix;
        if (batches.empty() || batches.back().passes.size() == gpu::max_submission_resources)
            batches.push_back({ordinal,{}});
        batches.back().passes.push_back({offset,index,cx,sh,uc});
        ++ordinal;
    }
};

// Only resolves draw inputs. The caller must verify stage semantics, queue
// effects (including prior writes to inputs or predicates), display ownership
// and initial attachment contents before consuming the returned records.
inline std::vector<ScopedIndexedDraw> reduce_draws(
    const gpu::SubmissionCapture& capture, uint32_t handle, uint32_t slot,
    uint64_t target, uint32_t width, uint32_t height, Bank* final_sh,
    std::span<const size_t> dispatches, OffscreenBindings* offscreen,
    std::vector<IndexedPassBindings>* passes, MixedReduction* mixed) {
    static_assert(std::endian::native == std::endian::little);
    gpu::validate_submission(capture, gpu::Layout::disjoint);
    require(!passes || (!handle && !offscreen && passes->empty()));
    require(capture.queue_id == 1 && slot < gpu::video_slot_count &&
            (handle || ((!dispatches.empty() || offscreen || passes) && !slot && !target && !width && !height)));
    const auto surface = handle ? gpu::rgba_tiles(target, width, height) : gpu::TiledSurface{};
    std::vector<gpu::Snapshot> snapshots;
    if (!mixed)
        for (const auto& r : capture.resources) snapshots.push_back({r.address, r.bytes});
    const auto memory = mixed ? mixed->inventory.memory() : std::span<const gpu::Snapshot>(snapshots);
    const auto& programs = mixed ? *mixed->result.programs : capture;
    auto fetch = [&](A address, size_t bytes) {
        require(address && !(address % 4));
        return gpu::resource_range(address, bytes, memory);
    };
    auto disjoint = [&](A address, size_t bytes) {
        gpu::check_resource_range(address, bytes);
        auto check = [&](A base, size_t size) {
            if (size) require(base >= address + bytes || (base < address && size <= address - base));
        };
        for (const auto& [base,data] : memory) check(base,data.size());
        if (mixed && mixed->inventory.chain())
            require(!mixed->inventory.chain()->overlaps(address,bytes));
        else check(capture.commands.address,capture.commands.words.size()*4);
        for (auto buf : {&capture.vertex, &capture.fragment})
            check(buf->address, buf->words.size()*4);
    };
    if (handle) disjoint(target, surface.size);
    Bank cx, sh, uc;
    cx.insert(initial_scissors.begin(), initial_scissors.end());
    auto c = [&](W i) { return get(cx, i); };
    auto address = [&](W lo, W hi) {
        require(c(hi) < 256);
        return (A(c(hi)) << 40) | (A(c(lo)) << 8);
    };
    std::vector<ScopedIndexedDraw> draws;
    std::vector<IndexedPassBindings> staged;
    const std::span<const W> words = capture.commands.words;
    gpu::DrawState index_state{.instances = 0}; // Unknown until NUM_INSTANCES.
    size_t indices_left = gpu::generic_vertex_budget, pairs_left = gpu::max_submission_bytes / 8;
    bool waited = false, flipped = false, child = false;
    bool taken = false;
    size_t delayed = SIZE_MAX;
    scoped_detail::IndexedRestores restores;
    for (size_t i = empty_context_prefix(words); i < words.size();) {
        const W op = words[i];
        size_t n = 2 + ((op >> 16) & 0x3fff);
        require(n <= words.size() - i);
        const auto p = words.subspan(i, n);
        const bool restoring = restores.contains(i,words.subspan(i));
        if (restoring || (flipped ? scoped_queue_user_write(p) : scoped_graphics_user_write(p))) {
            require(restoring ? !child && !flipped : flipped || !child);
            // A verified null SH list has no register values or memory reads.
            if (op != 0xc0036300)
                for (W j = 2; j < n; ++j) sh[p[1] + j - 2] = p[j];
            i += n;
            continue;
        }
        switch (op) {
        case 0xc0039f00: case 0xc0036300: case 0xc0036400: {
            require(!flipped && !child && p[3] == 0x80000000 && p[4] && p[4] <= pairs_left);
            pairs_left -= p[4];
            if (const auto grid = scoped_detail::delayed_grid(words.subspan(i)))
                delayed = i + grid;
            else if (const auto first = scoped_detail::leading_grid(words.subspan(i)))
                delayed = i + first;
            auto& bank = op == 0xc0039f00 ? cx : op == 0xc0036300 ? sh : uc;
            const auto base = A(p[1]) | (A(p[2]) << 32);
            require(base && !(base % 4));
            const auto table = mixed ? mixed->inventory.table(base,p[4]) : fetch(base,8ull*p[4]);
            for (size_t j = 0; j < table.size(); j += 8) {
                const auto reg = load<W>(table,j);
                require(reg < 0x400);
                bank[reg] = load<W>(table,j+4);
                if (op == 0xc0036400 && reg == 0x243) index_state.type = bank[reg];
            }
            break;
        }
        case 0xc0047600:
            require(!handle && passes);
            [[fallthrough]];
        case 0xc0087600: case 0xc00c7600: case 0xc00e7600: case 0xc0107600:
            require(!flipped && !child && (!waited || op == 0xc0107600) && p[1] == 0x240);
            for (W j = 2; j < n; ++j) sh[p[1] + j - 2] = p[j];
            // Direct launches must also match the planner's dispatch list.
            if ((op == 0xc0087600 || op == 0xc00c7600 ||
                 (!handle && (op == 0xc0047600 || op == 0xc00e7600))) &&
                i+n < words.size() && words[i+n] == 0xc0031500)
                delayed = i+n;
            break;
        case 0xc0031500:
            require(!waited && !child && !flipped && p[1] && p[2] && p[3] && p[4] == 0x41);
            if (offscreen) {
                require(offscreen->index.address && i == offscreen->dispatch);
            } else {
                require(i == delayed && !dispatches.empty() && dispatches.front() == i);
                dispatches = dispatches.subspan(1);
            }
            delayed = SIZE_MAX;
            break;
        case 0xc0017900:
            require(!flipped && !child && p[1] == 0x24a);
            uc[p[1]] = p[2];
            break;
        case 0xc0002f00: case 0xc0012600: case 0xc0001300: case 0xc0017a00:
            require(!flipped && !child);
            if (op == 0xc0017a00 && p[1] == 0x10000242) {
                uc[0x242] = p[2];
                break;
            }
            try {
                require(index_state.update(p, i));
            } catch (const gpu::Error&) {
                throw std::runtime_error("unsupported_scoped_indexed_draw");
            }
            if (op == 0xc0017a00) uc[0x243] = index_state.type;
            break;
        case 0xc0021018:
            require(handle && !waited && draws.empty() && p[1] == handle && p[2] == slot && !p[3]);
            if (mixed) require(mixed->ordinal == mixed->result.plan.pre_wait_count &&
                               i == mixed->result.plan.render_wait);
            waited = true;
            break;
        case 0xc0022000: {
            require(!child && !flipped && words.size() - i >= 12);
            require(handle ? !draws.empty() : passes != nullptr);
            const auto jump = scoped_predicated_jump(words.subspan(i, 12));
            if (load<A>(fetch(jump.predicate, 8), 0)) {
                require(!taken && passes && !staged.empty() && !mixed && !handle);
                require(sh.contains(8) == sh.contains(9));
                for (W reg : {0x48u,0x88u,0x108u,0x148u})
                    require(!sh.contains(reg) && !sh.contains(reg+1));
                const auto delta = scoped_detail::indexed_child(capture,jump);
                for (auto [reg,value] : delta.shader) sh[reg] = value;
                for (auto [reg,value] : delta.user_config) uc[reg] = value;
                require(delta.instances <= indices_left / 3);
                indices_left -= 3ull * delta.instances;
                index_state.instances = delta.instances;
                taken = true;
            }
            n = 12;
            // Only the display call restricts the remaining stream to a flip.
            child = handle != 0;
            break;
        }
        case 0xc004105c:
            require(!flipped && !draws.empty() && p[1] == handle && p[2] == slot && p[3] == 1);
            flipped = true;
            break;
        case 0xc0033500: case 0xc0042700: {
            gpu::DrawPacket packet;
            try {
                packet = index_state.decode(p, i);
            } catch (const gpu::Error&) {
                throw std::runtime_error("unsupported_scoped_indexed_draw");
            }
            require(!flipped && !child && !packet.predicated && !packet.initiator &&
                    !(index_state.type & 0xc0) && get(uc,0x242) == 4 &&
                    packet.count % 3 == 0 && packet.count <= indices_left / packet.instances);
            const size_t total = size_t(packet.count) * packet.instances;
            indices_left -= total;
            const W vertex_offset = get(uc,0x24a);
            if (mixed) {
                const auto& plan = mixed->result.plan;
                require(mixed->ordinal < plan.draws.size() && plan.draws[mixed->ordinal] == i &&
                        waited == (mixed->ordinal >= plan.pre_wait_count));
                if (!waited) {
                    // Prove the selected interval, retaining original indices,
                    // base vertex and instance count for the generic binder.
                    gpu::resource_range(packet.address,packet.bytes,memory);
                    mixed->append(i,packet,cx,sh,uc);
                    break;
                }
            }
            if (passes) {
                require(!waited && staged.size() < gpu::max_submission_resources);
                staged.push_back({i, packet, cx, sh, uc});
                break;
            }
            if (offscreen && i == offscreen->draw) {
                // Retain the complete selected interval. The feedback path
                // proves geometry against its evaluator before rendering.
                require(!waited);
                offscreen->index = packet;
                offscreen->cx = cx;
                offscreen->sh = sh;
                offscreen->uc = uc;
                break;
            }
            require(waited);
            require(address(0x318,0x390) == target && c(0x31b) == 0 && c(0x31c) == 0xa828 &&
                    c(0x31d) == 0 && c(0x31e) == 0x48 && c(0x3b8) == 0x4dc6c000 &&
                    c(0x3b0) == (((width-1) << 14) | (height-1)));
            require(address(0x321,0x3a0) == target && !c(0x323) && !c(0x324) && !c(0x325));
            // The blend state selects the supported binding layout. Shader
            // preparation verifies the matching variant before submission.
            const bool coverage = c(0x1e0) == 0x61070504;
            require((coverage || c(0x1e0) == gpu::indexed_source_over) && c(0x8e) == 15 && c(0x8f) == 15 && c(0x1c5) == 4 &&
                    !c(0x200) && !c(0x201) && c(0x203) == 0x10 && c(0x204) == 0x1080000 &&
                    c(0x205) == 0x240 && c(0x292) == 2);
            require(c(0x191) == 0 && c(0x192) == 3 && c(0x1b6) == 2 &&
                    c(0x1b3) == 2 && c(0x1b4) == 2 && c(0x1b8) == 0x1000000);
            const W extent = (height << 16) | width;
            require(!c(0xc) && c(0xd) == extent && !c(0x94) && c(0x95) == extent);
            // Graphics/src/State.cpp intersect uses 15-bit coordinates for
            // the window and generic scissors. TL bit 31 disables offset.
            require(!c(0x80));
            for (W reg : {0x81u, 0x90u}) {
                const W tl = c(reg), br = c(reg+1);
                require(!(tl & 0x7fffffffu) && !(br & 0x80008000u) &&
                        (br & 0x7fffu) >= width && (br >> 16) >= height);
            }
            const std::array viewport{width*0.5f, width*0.5f, height*-0.5f, height*0.5f, 1.f, 0.f};
            for (W j = 0; j < viewport.size(); ++j)
                require(std::bit_cast<float>(c(0x10f+j)) == viewport[j]);

            ScopedIndexedDraw draw{.vertex = program(programs, sh, true, i),
                                   .fragment = program(programs, sh, false, i)};
            draw.offset = i;
            draw.mask_address = address(0x31f,0x398);
            draw.mask_bytes = 4096ull * ((width+1023)/1024) * ((height+511)/512);
            require(draw.mask_address && !(draw.mask_address % 4096));
            disjoint(draw.mask_address, draw.mask_bytes);
            require(draw.mask_address >= target + surface.size || draw.mask_address + draw.mask_bytes <= target);
            require(draws.empty() || draws.front().mask_address == draw.mask_address);
            if (mixed) {
                // Pre-metadata primitives have no declared fetch layout.
                // Never downgrade a malformed declaration to a legacy draw.
                const bool translated = mixed->compile_display &&
                    gpu::program_detail::read_field(draw.vertex.header,8,8);
                require(draws.empty() || translated == !mixed->result.suffix.empty());
                if (translated) {
                    gpu::resource_range(packet.address,packet.bytes,memory);
                    mixed->append(i,packet,cx,sh,uc);
                    draws.push_back(std::move(draw));
                    break;
                }
                ++mixed->ordinal;
            }
            const W ps_resource = get(sh,0xb);
            require(get(sh,0x8b) == 0x30010 && !(ps_resource & ~0x3eu));
            const W ps_end = 12 + (ps_resource >> 1);
            draw.programs = {get(sh,0xc8), get(sh,0xc9), get(sh,8), get(sh,9)};
            // DrawState already checked element alignment and capacity.
            // A selected byte or halfword need not be dword-aligned.
            const auto raw = gpu::resource_range(packet.address, packet.bytes, memory);
            draw.indices.resize(total);
            for (size_t j = 0; j < packet.count; ++j) {
                auto& index = draw.indices[j];
                std::memcpy(&index, raw.data() + j * packet.width, packet.width);
                require(index <= UINT32_MAX - vertex_offset);
                index += vertex_offset;
            }
            std::array<W,8> vs{};
            for (W j = 0; j < vs.size(); ++j) vs[j] = get(sh,0x8c+j);
            auto first = std::span(draw.indices).first(packet.count);
            const auto view = gpu::resolve_indexed_attributes(vs, first, fetch,
                                                               gpu::AttributeMetadata::scoped_padding);
            draw.stream_id = view.stream_id;
            draw.vertices = fetch(view.selected_address, view.selected_bytes);
            draw.matrix_address = view.uniform;
            draw.vertex_uniform = fetch(view.uniform, 64);
            // All supported vertex inputs are per-vertex. Replay identical
            // triangles in instance order to preserve blending multiplicity.
            for (auto& index : first) index -= view.first;
            for (size_t j = packet.count; j < total; j += packet.count)
                std::ranges::copy(first, draw.indices.begin() + j);

            auto uniform = [&](W slot, W records) {
                // The final descriptor must fit the shader's declared user
                // range even when a previous draw left values in later slots.
                require(slot + 4 <= ps_end);
                const W ctrl = get(sh,slot+1);
                require((ctrl >> 16) == 16 && get(sh,slot+2) == records && get(sh,slot+3) == 0x4dfac);
                return fetch(get(sh,slot) | (A(ctrl & 65535) << 32), 16 * records);
            };
            if (coverage) {
                std::array<W,8> image{};
                for (W j = 0; j < image.size(); ++j) image[j] = get(sh,12+j);
                const bool rectangular = gpu::scoped_rect_mip_descriptor(image);
                const bool small = gpu::scoped_small_mip_descriptor(image);
                const auto bytes = gpu::scoped_mip_allocation(image);
                require(bytes != 0);
                require(get(sh,20) == 0x600 && get(sh,21) == 0xfff000 &&
                        get(sh,22) == 0x6f00000 && !get(sh,23));
                const auto base = A(image[0]) << 8;
                const auto skip = offscreen ? feedback_prefix(offscreen->producer(), base, bytes) : 0;
                if (skip) {
                    // Later draws borrow the same storage. Never resize an
                    // already bound span or substitute a different mip chain.
                    if (offscreen->sampled.empty()) {
                        const auto suffix = skip < bytes ? fetch(base + skip, bytes - skip) : Bytes{};
                        offscreen->sampled.resize(bytes);
                        std::ranges::copy(suffix, offscreen->sampled.begin() + skip);
                    }
                    require(offscreen->sampled.size() == bytes);
                    draw.texture = offscreen->sampled;
                } else draw.texture = fetch(base, bytes);
                draw.coverage = uniform(28, small ? 9 : rectangular ? 6 : 4);
                draw.fragment_uniform = uniform(24,2);
            } else {
                // One 8x8 standard-256 block, 1x1 RGBA8 image and clamp sampler.
                std::array<W,8> image{};
                for (W j = 0; j < image.size(); ++j) image[j] = get(sh,12+j);
                require(gpu::indexed_unit_image(image) && get(sh,20)==0x92 && get(sh,21)==0xfff000 &&
                        get(sh,22)==0x6500000 && !get(sh,23));
                draw.texture = fetch(A(get(sh,12)) << 8, 256).first(4);
                draw.fragment_uniform = uniform(24,1);
            }
            draws.push_back(std::move(draw));
            break;
        }
        // Non-draw effects are validated and retired separately by the caller.
        case 0xc0064900: case 0xc0004600: case 0xc0081000: case 0xc0055000:
        case 0xc0053c00: case 0xc0065800: break;
        case 0xc0027904: case 0xc0017904: require(p[1] == 0x342); break;
        default: throw std::runtime_error("unsupported_scoped_indexed_packet");
        }
        i += n;
    }
    require(flipped == bool(handle) && dispatches.empty());
    for (const auto& [reg,value] : initial_scissors) require(c(reg) == value);
    if (final_sh) *final_sh = std::move(sh);
    if (passes) *passes = std::move(staged);
    return draws;
}
} // namespace indexed_detail

inline std::vector<ScopedIndexedDraw> scoped_indexed_draws(
    const gpu::SubmissionCapture& capture, uint32_t handle, uint32_t slot,
    uint64_t target, uint32_t width, uint32_t height, indexed_detail::Bank* final_sh = nullptr,
    std::span<const size_t> dispatches = {}, OffscreenBindings* offscreen = nullptr,
    std::vector<IndexedPassBindings>* passes = nullptr) {
    return indexed_detail::reduce_draws(capture,handle,slot,target,width,height,final_sh,dispatches,offscreen,passes,nullptr);
}

// One immutable source for both planning and reduction. No batch escapes
// until the wait, display inputs, predicate, flip and restores all validate.
// The caller still owns display registration and ordered memory validation.
namespace indexed_detail {
inline MixedIndexedBindings inventory_draws(const IndexedLiveInventory& inventory,
        uint64_t target, uint32_t width, uint32_t height, bool compile_display=false) {
    MixedIndexedBindings result{plan_scoped_indexed(inventory)};
    const auto& plan = result.plan;
    indexed_detail::require(plan.handle && (compile_display || plan.pre_wait_count || inventory.chain()) &&
                            plan.pre_wait_count < plan.draws.size() &&
                            !plan.offscreen_draw && !plan.offscreen_dispatch);
    auto programs = std::make_unique<gpu::SubmissionCapture>();
    size_t available = gpu::max_submission_bytes;
    using Source = IndexedOperand::Source;
    for (const auto& [address,size,role] : inventory.operands()) {
        if (role != Source::shader_header && role != Source::shader_code) continue;
        if (size > available || programs->resources.size() == gpu::max_submission_resources)
            throw gpu::Error{"indexed_binding_program_limit",0,address,size,"resource"};
        available -= size;
        const auto bytes = gpu::resource_range(address,size,inventory.memory());
        programs->resources.push_back({address,{bytes.begin(),bytes.end()}});
    }
    result.programs = std::move(programs);
    indexed_detail::MixedReduction mixed{inventory,result,compile_display};
    result.display = indexed_detail::reduce_draws(inventory.diagnostic(),plan.handle,plan.index,target,
        width,height,&result.final_sh,plan.dispatches,nullptr,nullptr,&mixed);
    indexed_detail::require(mixed.ordinal == plan.draws.size() &&
                            result.display.size() == plan.draws.size()-plan.pre_wait_count);
    return result;
}
} // namespace indexed_detail
inline MixedIndexedBindings scoped_mixed_indexed_draws(const IndexedLiveInventory& inventory,
        uint64_t target, uint32_t width, uint32_t height, bool compile_display=false) {
    auto result = indexed_detail::inventory_draws(inventory,target,width,height,compile_display);
    indexed_detail::require(compile_display || result.plan.pre_wait_count);
    return result;
}
// The display spans must never outlive a temporary inventory.
inline MixedIndexedBindings scoped_mixed_indexed_draws(const IndexedLiveInventory&&,
        uint64_t, uint32_t, uint32_t, bool=false) = delete;
} // namespace ps5::runtime::live_profile
