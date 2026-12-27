#pragma once
#include "batch_renderer.hpp"
#include "gpu/first_draw_inputs.hpp"
#include "gpu/draw_requirements.hpp"
#include "gpu/draw_surfaces.hpp"
#include "gpu/surface_history.hpp"

#include <string_view>

// Self-contained PS5S subset of ordered fills and automatic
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

public:
    enum class Mode { normal, first_draw };

private:

    static BatchFragment batch_profile(ps5::gpu::fragment_resource::Profile profile) {
        using enum ps5::gpu::fragment_resource::Profile;
        switch (profile) {
        case modulated: return BatchFragment::modulated;
        case masked: return BatchFragment::masked;
        case interpolated: return BatchFragment::interpolated;
        case alpha_composite: return BatchFragment::alpha_composite;
        case horizontal_filter: return BatchFragment::horizontal_filter;
        case vertical_filter: return BatchFragment::vertical_filter;
        case procedural: return BatchFragment::procedural;
        case color: return BatchFragment::color;
        case primitive: break;
        }
        throw ps5::gpu::Error{"unsupported_fragment_profile", 0};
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
        const auto pair = parameter_buffer(draw).load<2>(0, memory);
        const auto phase = phase_buffer(draw).load<1>(0x570, memory);
        return {std::bit_cast<float>(pair[0]), std::bit_cast<float>(pair[1]),
                std::bit_cast<float>(phase[0])};
    }

    static float filter_step(const Event& draw, Memory memory, const ps5::gpu::WordBuffer& code) {
        using namespace ps5::gpu;
        constexpr auto load = FilterProgram::step();
        const auto raw = phase_buffer(draw).load<1>(load.byte_offset, memory);
        const float spacing = std::bit_cast<float>(raw[0]);
        try {
            validate_filter_spacing(spacing, load.offset);
        } catch (Error& e) {
            e.at_word("fragment", code.words);
            e.locate(0, 0, code.address);
            throw;
        }
        return spacing;
    }

    void append(const ps5::gpu::SubmissionCapture& capture, const Event& cmd, Memory memory,
                ps5::gpu::SurfaceHistory& history,
                ps5::gpu::FramePolicy policy, ps5::gpu::WindowOffset initial) {
        using namespace ps5::gpu;
        if (draws.size() >= 128) throw Error{"batch_draw_limit", cmd.offset};
        const Word write_mask = resolve_write_mask(cmd);
        const auto target = tiled_target(cmd);
        // NUM_INTERP selects the export route. The registered shader
        // determines which SH words are images, samplers or scalar buffers.
        const Word count = cmd.require(0xa1b6);
        auto fragment = resolve_draw_fragment(capture, cmd, count);
        const auto profile = fragment.profile;
        const auto sampled = draw_surfaces(cmd, profile);
        versions.push_back(history.draw(sampled, target, cmd.offset));
        auto raster = resolve_raster(cmd, target.width, target.height, initial, policy);
        if (raster.blend_equations) {
            raster.blend = batch_blend_mode(cmd.require(0xa1e0), cmd.offset);
            raster.blend_equations.reset();
        }
        const PrimitiveViews inputs(cmd, memory, policy);
        const auto view = inputs.checked_vertices();
        auto& owned = storage.emplace_back();
        owned.vertex = resolve_primitive_vertex(capture, cmd);
        owned.fragment = std::move(fragment.code);
        constexpr size_t bytes = PrimitiveProgram::record_bytes;
        owned.packed.resize(cmd.count * bytes);
        for (size_t i = 0; i < cmd.count; ++i)
            std::copy_n(view.bytes.data() + i * view.stride, bytes, owned.packed.data() + i * bytes);

        const auto route = count == 1 ? PrimitiveRoute::modulation_param1 : PrimitiveRoute::interpolated;
        BatchDraw draw{bind(sampled[0]), bind(target),
                       owned.vertex.words, owned.fragment.words, owned.packed, raster,
                       route, inputs.viewport(), inputs.dimensions(), {}, write_mask, batch_profile(profile)};
        // Bind an active all-zero T# to the constant zero image. Inactive
        // slots stay empty even when their SGPRs retain older descriptors.
        for (size_t slot = 1; slot < draw_surface_count(profile); ++slot)
            draw.extra_sources[slot-1] = bind(sampled[slot]);
        if (fragment_resource::uses_parameters(profile))
            draw.modulation = parameters(cmd, memory);
        if (profile == fragment_resource::Profile::color) {
            // The same s12 descriptor supplies two disjoint snapshots.
            // Keep all four lanes for per-draw validation on cache hits.
            const auto rgba = phase_buffer(cmd).load<4>(ColorProgram::color_offset, memory);
            draw.color = std::bit_cast<std::array<float,4>>(rgba);
        }
        if (fragment_resource::is_filter(profile))
            draw.filter_step = filter_step(cmd, memory, owned.fragment);
        draws.push_back(draw);
    }

    static bool touches(const ps5::gpu::SurfaceDependencies& previous, Address address) {
        if (previous.after.address == address) return true;
        return std::ranges::any_of(previous.sampled, [&](const auto& read) {
            return read && read->address == address;
        });
    }

    static void identify(ps5::gpu::Error& e, const ps5::gpu::WordBuffer& commands,
                         size_t packet, size_t prior_draws, bool at_draw) {
        if (at_draw) e.draw_index = prior_draws;
        else e.prior_draws = prior_draws;
        // Keep the established adapter diagnostic for unsupported SPI routes.
        if (std::string_view(e.reason) == "unsupported_input_control")
            e.reason = "unsupported_interpolators";
        // Decoders report word offsets inside a shader, with the operation
        // and relocated PC. Keep those more precise diagnostics intact.
        const std::string_view stage = e.stage ? e.stage : "";
        if (stage == "vertex" || stage == "fragment" || stage == "compute") return;
        e.offset = packet;
        if (!e.stage) e.at_word("packet", commands.words);
        e.word_address = commands.address + packet * sizeof(Word);
    }

    static FillBatch ordered_fills(const ps5::gpu::SubmissionCapture& capture, Mode mode) try {
        return FillBatch(capture, mode == Mode::first_draw ? FillScope::initial : FillScope::all,
                         mode == Mode::first_draw ? ps5::gpu::FramePolicy::generic
                                                   : ps5::gpu::FramePolicy::profiled);
    } catch (ps5::gpu::Error& e) {
        // Dispatch validation retains its location directly. Earlier
        // packet binding checks can fail before the frame is reduced.
        using namespace ps5::gpu;
        if (!e.prior_draws && e.offset && (!e.stage || std::string_view(e.stage) == "packet")) {
            std::vector<Snapshot> memory;
            for (const auto& r : capture.resources) memory.push_back({r.address,r.bytes});
            try {
                size_t prior = 0;
                for (const auto& p : inspect({capture.commands.words, memory})) {
                    if (p.offset == e.offset) {
                        identify(e, capture.commands, p.offset, prior, p.opcode == 0x2d);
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
    explicit ObservedBatch(const ps5::gpu::SubmissionCapture& capture)
        : ObservedBatch(capture, Mode::normal) {}

    ObservedBatch(const ps5::gpu::SubmissionCapture& capture, Mode mode)
        : fills(ordered_fills(capture, mode)) {
        using namespace ps5::gpu;
        std::optional<FirstDrawInputs> first_plan;
        if (mode == Mode::first_draw) {
            first_plan = first_draw_inputs(capture);
            if (!first_plan->dimensions_valid || !first_plan->surface_history_valid ||
                !first_plan->all_dependencies_captured)
                throw Error{"first_draw_not_renderable", first_plan->draw_offset};
        }
        std::vector<Snapshot> memory;
        for (const auto& r : capture.resources) memory.push_back({r.address,r.bytes});
        const auto frame = CommandReducer{}.reduce_frame({capture.commands.words,memory},
                                                         capture.commands.address,
                                                         mode == Mode::first_draw ? FramePolicy::generic
                                                                                  : FramePolicy::profiled);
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
                    append(capture, cmd, memory, history,
                           mode == Mode::first_draw ? FramePolicy::generic : FramePolicy::profiled,
                           mode == Mode::first_draw && frame.reset_state == 0
                               ? WindowOffset::verified_reset_zero : WindowOffset::unknown);
                    if (mode == Mode::first_draw) {
                        const auto& actual = versions.back();
                        for (const auto& dependency : first_plan->dependencies) {
                            if (dependency.kind == FirstDrawDependencyKind::target &&
                                (dependency.surface_version != actual.before.version ||
                                 dependency.producer_offset != actual.before.offset))
                                throw Error{"first_draw_version_mismatch", cmd.offset};
                            if (dependency.kind == FirstDrawDependencyKind::sampled_image) {
                                const auto slot = std::ranges::find_if(actual.sampled, [&](const auto& state) {
                                    return state && state->address == dependency.address;
                                });
                                if (slot == actual.sampled.end() ||
                                    !dependency.surface_version || (*slot)->version != *dependency.surface_version ||
                                    dependency.producer_offset != (*slot)->offset)
                                    throw Error{"first_draw_version_mismatch", cmd.offset};
                            }
                        }
                        break;
                    }
                    released = false;
                }
                acquired = false;
            } catch (Error& e) {
                identify(e, capture.commands, cmd.offset, draws.size(), cmd.kind == CommandKind::draw);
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
    std::array<Word, 2> final_dimensions() const {
        const auto target = std::ranges::find(images, draws.back().target, &BatchImage::id);
        if (target == images.end()) throw ps5::gpu::Error{"missing_final_target", 0};
        return {target->width, target->height};
    }
#ifdef __OBJC__
private:
    friend class ps5::gpu::metal::Executor;
    int prepare(BatchRenderer& renderer, uint64_t token, BatchRenderer::Pending& pending) const {
        return renderer.prepare(images, draws, draws.back().target, &fills, token, pending);
    }
public:
    int submit(BatchRenderer& renderer, uint64_t token, BatchRenderer::Completion completion) const {
        return renderer.submit(images, draws, draws.back().target, &fills, token, completion);
    }
#endif
    int run(BatchRenderer& renderer, std::vector<uint8_t>& rgba) const {
        return renderer.run(images, draws, draws.back().target, rgba, &fills);
    }
    int run_target(BatchRenderer& renderer, Address target, std::vector<uint8_t>& rgba) const {
        return renderer.run(images, draws, target, rgba, &fills);
    }
    int run_visibility(BatchRenderer& renderer, std::vector<uint8_t>& rgba, bool& visible) const {
        return renderer.run_visibility(images, draws, draws.back().target, rgba, visible, &fills);
    }
};
