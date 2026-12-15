#include "mixed_sequence.hpp"
#include "gpu/draw_requirements.hpp"
#include "gpu/raster.hpp"
#include "gpu/surface_history.hpp"

#include <iostream>

namespace {
using namespace ps5::gpu;
using mixed_sequence::image;
using fragment_resource::Profile;

void require(bool condition, const char* what) {
    if (!condition) throw std::runtime_error(what);
}

void verify(bool alternate, size_t prefix) {
    const auto original = mixed_sequence::fixture(alternate, prefix);
    const auto c = decode_submission(encode_submission(original));
    require(c == original && c.origin == Origin::generated, "PS5S round trip");
    const auto plan = draw_requirements(c);
    require(plan.draws.size() == prefix, "missing draw");
    require(plan.ranges.size() == 5u + (prefix >= 5) + (prefix == 18), "scalar count");
    for (const auto& range : plan.ranges) require(range.captured, "missing scalar");

    std::vector<Snapshot> memory;
    for (const auto& r : c.resources) memory.push_back({r.address, r.bytes});
    const auto frame = CommandReducer{}.reduce_frame({c.commands.words, memory}, c.commands.address);
    SurfaceHistory history;
    std::array<SurfaceState,15> writers{};
    size_t draws = 0, fills = 0, acquires = 0;
    constexpr Word destinations[]{0,1,2,3,4,5,6,7,8,9,10,0,11,12,13,13,14,0};
    constexpr Word prior[]{0,0,0,0,0,0,0,0,0,0,0,0,3,3,4,6,6,17};
    constexpr Word input[]{0,1,2,11,12,13,4,4,4,4,4,4,4,4,4,4,4,0};
    constexpr Word output[]{1,2,3,12,13,12,14,14,14,14,14,14,14,14,14,14,14,6};
    for (const auto& event : frame.events) {
        if (const auto* sync = std::get_if<SyncEvent>(&event)) {
            if (sync->kind == SyncOp::acquire_global) {
                history.acquire(*sync);
                ++acquires;
            }
            continue;
        }
        const auto& cmd = std::get<CommandEvent>(event);
        if (cmd.kind == CommandKind::dispatch) {
            require(fills < std::size(prior) && draws == prior[fills], "misplaced dispatch");
            const FillDispatch dispatch(cmd);
            const fragment_resource::Binding binding{Word(dispatch.entry() >> 8),
                                                      Word(dispatch.entry() >> 40), cmd.offset};
            const auto registrations = std::ranges::count_if(c.resources, [&](const auto& r) {
                return fragment_resource::match(r, binding, fragment_resource::Stage::compute).has_value();
            });
            require(registrations == 1 && std::ranges::equal(dispatch.code(memory), batch_shaders::fill),
                    "fill registration");
            const auto slot = destinations[fills++];
            const auto extent = rgba_tiles(image(slot), slot == 14 ? 1280 : 320, slot == 14 ? 720 : 180);
            extent.check_clear(dispatch.destination(), dispatch.payload());
            if (slot == 0) {
                const Word color = fills == 1 ? 0xff101010 :
                    fills == 12 ? (alternate ? 0xffff6080 : 0xff8040ff) :
                                  (alternate ? 0xc85a1905 : 0x0a463c32);
                require(dispatch.payload()[0] == color, "reused input color");
            }
            auto& state = writers[slot];
            state = {image(slot), state.version+1, SurfaceWriter::clear, cmd.offset};
            require(history.clear(dispatch.destination(), dispatch.payload(), cmd.offset) == state,
                    "clear version");
            continue;
        }

        const auto& inputs = plan.draws.at(draws);
        const auto src = input[draws], dst = output[draws];
        const auto n = ++draws;
        const bool tiled = n >= 7 && n <= 17;
        const auto expected = n == 1 ? Profile::modulated : n == 4 ? Profile::alpha_composite :
            n == 5 ? Profile::horizontal_filter : n == 6 ? Profile::vertical_filter :
            n == 18 ? Profile::procedural : Profile::masked;
        require(resolve_draw_fragment(c, cmd, cmd.require(0xa1b6)).profile == expected,
                "fragment registration");
        require(std::ranges::equal(resolve_primitive_vertex(c, cmd).words, batch_shaders::vertex),
                "vertex registration");
        require(inputs.offset == cmd.offset && !inputs.missing_window_offset &&
                cmd.require(0xa080) == 0, "window offset");
        require(inputs.parameters.has_value() == (n == 1 || n == 18) &&
                inputs.phase.has_value() == inputs.parameters.has_value() &&
                inputs.filter_step.has_value() == (n == 5 || n == 6), "scalar usage");
        if (inputs.parameters)
            require(plan.ranges.at(*inputs.parameters).address == (n == 1 ? 0x16000 : 0x17000) &&
                    plan.ranges.at(*inputs.phase).address == 0x15570, "phase or parameters");
        if (inputs.filter_step)
            require(plan.ranges.at(*inputs.filter_step).address == 0x15584, "filter spacing");

        const auto tile = tiled ? n-7 : 0;
        const Word first = tiled ? 1104+144*tile : n == 3 ? 24 : 0;
        const Word count = tiled ? 144 : n == 2 ? 24 : n == 3 ? 12 : 6;
        const auto vertices = PrimitiveViews(cmd, memory).checked_vertices();
        require(cmd.count == count && cmd.first_vertex() == first &&
                vertices.address == (count == 6 ? 0x1000000 : 0x2000000 + 32*first), "vertex slice");
        const auto target = tiled_target(cmd);
        require(target == rgba_tiles(image(dst), tiled ? 1280 : 320, tiled ? 720 : 180), "target");
        const auto raster = resolve_raster(cmd, target.width, target.height);
        require(raster.x == 320*(tile%4) && raster.y == 180*(tile/4) &&
                raster.width == 320 && raster.height == 180 &&
                raster.blend == (n == 18 ? BlendMode::additive : BlendMode::disabled) &&
                resolve_write_mask(cmd) == (n == 4 ? 14 : 15), "viewport or blend");

        std::array<std::optional<TiledSurface>,3> sampled{};
        std::array<std::optional<SurfaceState>,3> reads{};
        const Word slots[]{src,2,5};
        std::array<Word,4> sampler{};
        for (Word i = 0; i < 4; ++i) sampler[i] = cmd.require((n == 4 ? 0x2c24 : 0x2c14) + i);
        for (Word i = 0; i < (n == 4 ? 3u : 1u); ++i) {
            std::array<Word,8> descriptor{};
            for (Word j = 0; j < 8; ++j) descriptor[j] = cmd.require(0x2c0c+8*i+j);
            sampled[i] = tiled_image(descriptor, sampler);
            reads[i] = writers[slots[i]];
        }
        const auto result = history.draw(sampled, target, cmd.offset);
        require(result.sampled == reads && result.before == writers[dst], "prior versions");
        writers[dst] = {image(dst), writers[dst].version+1, SurfaceWriter::draw, cmd.offset};
        require(result.after == writers[dst], "written version");
    }
    require(draws == prefix && fills == size_t(std::ranges::count_if(prior, [&](Word d){ return d < prefix; })),
            "event counts");
    require(acquires == prefix + (prefix >= 4) + (prefix >= 5) + (prefix >= 7) + (prefix == 18),
            "global acquires");
}
}

int main() try {
    for (bool alternate : {false,true})
        for (size_t prefix = 1; prefix <= 18; ++prefix)
            verify(alternate, prefix);
} catch (const Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
