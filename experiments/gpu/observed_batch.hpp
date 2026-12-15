#pragma once
#include "batch_renderer.hpp"
#include "gpu/primitive_views.hpp"
#include "gpu/shader/fragment_resource.hpp"
#include "gpu/tiled.hpp"

// Self-contained PS5S subset. Only the initial fill dispatches and the
// following automatic triangle draws are executable. Never publish scratch
// labels, update guest memory or treat the final target as a display flip.
class ObservedBatch {
    using Address = ps5::gpu::Address;
    using Word = ps5::gpu::Word;
    using Event = ps5::gpu::CommandEvent;
    using Memory = std::span<const ps5::gpu::Snapshot>;

    struct Storage {
        ps5::gpu::WordBuffer vertex, fragment;
        std::vector<uint8_t> packed;
    };
    FillBatch fills;
    std::vector<Storage> storage;
    std::vector<BatchImage> images;
    std::vector<BatchDraw> draws;

    template<std::size_t N>
    static auto registers(const Event& draw, Word start) {
        std::array<Word,N> words;
        for (Word i = 0; i < N; ++i) words[i] = draw.require(start+i);
        return words;
    }

    Address bind(ps5::gpu::TiledSurface surface, size_t offset) {
        using namespace ps5::gpu;
        for (const auto& image : images) {
            if (image.id != surface.address) continue;
            if (image.width != surface.width || image.height != surface.height)
                throw Error{"incompatible_surface_view", offset, surface.address};
            return image.id; // Preserve all intervening native draws.
        }
        for (size_t i = 0; i < fills.destinations(); ++i) {
            const auto extent = fills.extent(i);
            if (extent.address != surface.address) continue;
            surface.check_clear(extent, fills.expected(i));
            images.push_back({surface.address, surface.width, surface.height,
                              4 * surface.width, {}, surface.address});
            return surface.address;
        }
        throw Error{"missing_tiled_clear", offset, surface.address, surface.size, "resource"};
    }

    Address sample(const Event& cmd) {
        using namespace ps5::gpu;
        const auto image = registers<8>(cmd, 0x2c0c);
        const auto sampler = registers<4>(cmd, 0x2c14);
        if (!unbound_image(image, sampler))
            return bind(tiled_image(image, sampler), cmd.offset);
        // A one-texel constant implements the ISA's unbound result for
        // every coordinate. Its ID lies outside the 48-bit guest range.
        constexpr Address unbound = Address{1} << 48;
        static constexpr std::array<uint8_t,4> zero{};
        if (std::ranges::find(images, unbound, &BatchImage::id) == images.end())
            images.push_back({unbound, 1, 1, 4, zero});
        return unbound;
    }

    static std::array<float,3> parameters(const Event& draw, Memory memory) {
        using namespace ps5::gpu;
        // The Metal translator checks the matching SBASE and SMEM offsets.
        const auto pair = Float4Buffer(registers<4>(draw, 0x2c1c), 1).load<2>(0, memory);
        const auto phase = Float4Buffer(registers<4>(draw, 0x2c18), 91).load<1>(0x570, memory);
        return {std::bit_cast<float>(pair[0]), std::bit_cast<float>(pair[1]),
                std::bit_cast<float>(phase[0])};
    }

    void append(const ps5::gpu::SubmissionCapture& capture, const Event& cmd, Memory memory) {
        using namespace ps5::gpu;
        if (draws.size() >= 128) throw Error{"batch_draw_limit", cmd.offset};
        // The only cached attachment writes all four channels of MRT0.
        // Require both CB_TARGET_MASK and CB_SHADER_MASK explicitly.
        if (cmd.require(0xa08e) != 15 || cmd.require(0xa08f) != 15)
            throw Error{"unsupported_color_mask", cmd.offset};
        const auto target = tiled_target(cmd);
        const auto source = sample(cmd);
        if (target.address == source) throw Error{"surface_feedback", cmd.offset};
        const auto raster = resolve_raster(cmd, target.width, target.height);
        const PrimitiveViews inputs(cmd, memory);
        const auto view = inputs.checked_vertices();
        auto& owned = storage.emplace_back();
        owned.vertex = resolve_primitive_vertex(capture, cmd);
        constexpr size_t bytes = PrimitiveProgram::record_bytes;
        owned.packed.resize(cmd.count * bytes);
        for (size_t i = 0; i < cmd.count; ++i)
            std::copy_n(view.bytes.data() + i * view.stride, bytes, owned.packed.data() + i * bytes);

        // SPI_PS_IN_CONTROL.NUM_INTERP and SPI_PS_INPUT_CNTL_n.
        // Accept only the two direct, perspective-correct export routes.
        const Word count = cmd.require(0xa1b6);
        const Word first = cmd.require(0xa191);
        PrimitiveRoute route;
        std::array<float,3> modulation{};
        if (count == 1 && first == 1) {
            route = PrimitiveRoute::modulation_param1;
            owned.fragment = resolve_bound_modulation(capture, cmd);
            modulation = parameters(cmd, memory);
        } else if (count == 2 && first == 0 && cmd.require(0xa192) == 1) {
            route = PrimitiveRoute::interpolated;
            owned.fragment = resolve_bound_masked(capture, cmd);
        } else throw Error{"unsupported_interpolators", cmd.offset};

        draws.push_back({source, bind(target, cmd.offset),
                         owned.vertex.words, owned.fragment.words, owned.packed, raster,
                         route, inputs.viewport(), inputs.dimensions(), modulation});
    }

public:
    explicit ObservedBatch(const ps5::gpu::SubmissionCapture& capture) : fills(capture) {
        using namespace ps5::gpu;
        std::vector<Snapshot> memory;
        for (const auto& r : capture.resources) memory.push_back({r.address,r.bytes});
        // Resolve entries only from unmodified events of this same capture.
        const auto frame = CommandReducer{}.reduce_frame({capture.commands.words,memory},
                                                         capture.commands.address);
        // The reducer validates self-contained scratch writes, waits and
        // acquires. No external observer can see those labels. Implement
        // the required producer/consumer order with tracked Metal resources.
        bool acquired = false;
        for (const auto& event : frame.events) {
            if (const auto* sync = std::get_if<SyncEvent>(&event)) {
                if (sync->kind == SyncOp::acquire_global) acquired = true;
                continue;
            }
            const auto& cmd = std::get<Event>(event);
            if (cmd.kind == CommandKind::dispatch) {
                if (!draws.empty()) throw Error{"late_batch_dispatch", cmd.offset};
            } else {
                if (!acquired) throw Error{"missing_batch_acquire", cmd.offset};
                append(capture, cmd, memory);
            }
            acquired = false;
        }
        if (draws.empty()) throw Error{"missing_draw", capture.commands.words.size()};
    }

    // Draw spans borrow the owned program and vertex allocations.
    ObservedBatch(const ObservedBatch&) = delete;
    ObservedBatch& operator=(const ObservedBatch&) = delete;

    size_t draw_count() const { return draws.size(); }
    size_t image_count() const { return images.size(); }
#ifdef __OBJC__
    int submit(BatchRenderer& renderer, uint64_t token, BatchRenderer::Completion completion) const {
        return renderer.submit(images, draws, draws.back().target, &fills, token, completion);
    }
#endif
    int run(BatchRenderer& renderer, std::vector<uint8_t>& rgba) const {
        return renderer.run(images, draws, draws.back().target, rgba, &fills);
    }
};
