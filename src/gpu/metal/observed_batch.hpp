#pragma once
#include "batch_renderer.hpp"
#include "gpu/primitive_views.hpp"
#include "gpu/shader/fragment_resource.hpp"
#include "gpu/surface_history.hpp"

#include <string_view>

// Self-contained PS5S subset of ordered fills and automatic triangle
// draws with tracked attachment loads and samples. Never publish scratch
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
    std::vector<ps5::gpu::SurfaceDependencies> versions;

    template<std::size_t N>
    static auto registers(const Event& draw, Word start) {
        std::array<Word,N> words;
        for (Word i = 0; i < N; ++i) words[i] = draw.require(start+i);
        return words;
    }

    // SurfaceHistory has already verified coverage and geometry at the
    // point of use. A future dispatch is never proof of initialization.
    Address bind(std::optional<ps5::gpu::TiledSurface> surface) {
        if (surface) {
            if (std::ranges::find(images, surface->address, &BatchImage::id) == images.end())
                images.push_back({surface->address, surface->width, surface->height,
                                  4 * surface->width, {}, surface->address});
            return surface->address;
        }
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

    void append(const ps5::gpu::SubmissionCapture& capture, const Event& cmd, Memory memory,
                ps5::gpu::SurfaceHistory& history) {
        using namespace ps5::gpu;
        if (draws.size() >= 128) throw Error{"batch_draw_limit", cmd.offset};
        // The only cached attachment writes all four channels of MRT0.
        // Require both CB_TARGET_MASK and CB_SHADER_MASK explicitly.
        if (cmd.require(0xa08e) != 15 || cmd.require(0xa08f) != 15)
            throw Error{"unsupported_color_mask", cmd.offset};
        const auto target = tiled_target(cmd);
        std::array<std::optional<TiledSurface>,3> sampled{};
        const auto image = registers<8>(cmd, 0x2c0c);
        const auto sampler = registers<4>(cmd, 0x2c14);
        if (!unbound_image(image, sampler)) sampled[0] = tiled_image(image, sampler);
        versions.push_back(history.draw(sampled, target, cmd.offset));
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

        draws.push_back({bind(sampled[0]), bind(target),
                         owned.vertex.words, owned.fragment.words, owned.packed, raster,
                         route, inputs.viewport(), inputs.dimensions(), modulation});
    }

    static bool touches(const ps5::gpu::SurfaceDependencies& previous, Address address) {
        if (previous.after.address == address) return true;
        return std::ranges::any_of(previous.sampled, [&](const auto& read) {
            return read && read->address == address;
        });
    }

    static void identify(ps5::gpu::Error& e, const ps5::gpu::WordBuffer& commands,
                         size_t packet, size_t prior_draws) {
        e.draw_index = prior_draws;
        // Decoders report word offsets inside a shader, with the operation
        // and relocated PC. Keep those more precise diagnostics intact.
        const std::string_view stage = e.stage ? e.stage : "";
        if (stage == "vertex" || stage == "fragment" || stage == "compute") return;
        e.offset = packet;
        if (!e.stage) e.at_word("packet", commands.words);
        e.word_address = commands.address + packet * sizeof(Word);
    }

    static FillBatch ordered_fills(const ps5::gpu::SubmissionCapture& capture) try {
        return FillBatch(capture, FillScope::all);
    } catch (ps5::gpu::Error& e) {
        // Fill registration and alias checks run before this adapter walks
        // the frame. Recover the boundary for packet errors on this path.
        using namespace ps5::gpu;
        if (e.offset && (!e.stage || std::string_view(e.stage) == "packet")) {
            std::vector<Snapshot> memory;
            for (const auto& r : capture.resources) memory.push_back({r.address,r.bytes});
            try {
                size_t prior = 0;
                for (const auto& p : inspect({capture.commands.words, memory})) {
                    if (p.offset == e.offset) {
                        identify(e, capture.commands, p.offset, prior);
                        break;
                    }
                    if (p.opcode == 0x2d) ++prior;
                }
            } catch (const Error&) {
                // A malformed packet stream may not have a draw ordinal.
            }
        }
        throw;
    }

public:
    explicit ObservedBatch(const ps5::gpu::SubmissionCapture& capture) : fills(ordered_fills(capture)) {
        using namespace ps5::gpu;
        std::vector<Snapshot> memory;
        for (const auto& r : capture.resources) memory.push_back({r.address,r.bytes});
        const auto frame = CommandReducer{}.reduce_frame({capture.commands.words,memory},
                                                         capture.commands.address);
        SurfaceHistory history;
        size_t next = 0;
        bool acquired = false, released = true;
        for (const auto& event : frame.events) {
            if (const auto* sync = std::get_if<SyncEvent>(&event)) {
                // The reducer checked the full release/wait/acquire sequence.
                if (sync->kind == SyncOp::acquire_global) {
                    history.acquire(*sync);
                    acquired = released = true;
                }
                continue;
            }
            const auto& cmd = std::get<Event>(event);
            try {
                if (cmd.kind == CommandKind::dispatch) {
                    if (next == fills.dispatches()) throw Error{"invalid_batch_fill_order", cmd.offset};
                    const auto step = fills.step(next++);
                    if (step.offset != cmd.offset || step.prior_draws != draws.size())
                        throw Error{"invalid_batch_fill_order", cmd.offset};
                    // Unrelated dispatches do not release the last draw's
                    // textures. Require synchronization before overwriting.
                    if (!released && touches(versions.back(), step.extent.address))
                        throw Error{"missing_batch_release", cmd.offset,
                                    step.extent.address, step.extent.size, "resource"};
                    history.clear(step.extent, step.expected, cmd.offset);
                } else {
                    if (!acquired) throw Error{"missing_batch_acquire", cmd.offset};
                    append(capture, cmd, memory, history);
                    released = false;
                }
                acquired = false;
            } catch (Error& e) {
                identify(e, capture.commands, cmd.offset, draws.size());
                throw;
            }
        }
        if (next != fills.dispatches()) throw Error{"invalid_batch_fill_order", fills.step(next).offset};
        if (draws.empty()) throw Error{"missing_draw", capture.commands.words.size()};
    }

    // Draw spans borrow the owned program and vertex allocations.
    ObservedBatch(const ObservedBatch&) = delete;
    ObservedBatch& operator=(const ObservedBatch&) = delete;

    size_t draw_count() const { return draws.size(); }
    const ps5::gpu::SurfaceDependencies& dependencies(size_t draw_index) const {
        return versions.at(draw_index);
    }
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
