#include "gpu/raster.hpp"

#include <bit>
#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace ps5::gpu;

static void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

static Word fp(float value) { return std::bit_cast<Word>(value); }

static auto reduce(Word change = 0x94, Word value = 0x80040002, Word topology = 4) {
    Word pairs[]{
        0x10f, fp(8), 0x110, fp(10), 0x111, fp(-4), 0x112, fp(6),
        0x113, fp(1), 0x114, fp(0), 0x94, 0x80000000, 0x95, 0x00100020,
        0x1e0, 0x65010504, 0x242, topology, change, value
    };
    Snapshot ranges[]{{0x1000, {reinterpret_cast<const uint8_t*>(pairs), sizeof(pairs)}}};
    CommandReducer reducer;
    Word setup[]{0xc0039f00, 0x1000, 0, 0x80000000, 9};
    reducer.reduce({setup, ranges});
    Word draws[]{0xc0036400, 0x1048, 0, 0x80000000, 1,
                 0xc0012d00, 3, 2,
                 0xc0039f00, 0x1050, 0, 0x80000000, 1,
                 0xc0012d00, 3, 2};
    return reducer.reduce({draws, ranges});
}

static CommandEvent observed(std::optional<Word> window, Word tl = 0) {
    std::vector<Word> cx{
        0x10f, fp(160), 0x110, fp(160), 0x111, fp(-90), 0x112, fp(90),
        0x113, fp(1), 0x114, 0, 0x94, tl, 0x95, 0x00b40140, 0x1e0, 0x61610504
    };
    if (window) cx.insert(cx.end(), {0x80, *window});
    const Word uc[]{0x242, 4};
    Snapshot ranges[]{
        {0x1000, {reinterpret_cast<const uint8_t*>(cx.data()), cx.size()*sizeof(Word)}},
        {0x2000, {reinterpret_cast<const uint8_t*>(uc), sizeof(uc)}}
    };
    Word words[]{0xc0039f00, 0x1000, 0, 0x80000000, Word(cx.size()/2),
                 0xc0036400, 0x2000, 0, 0x80000000, 1, 0xc0012d00, 3, 2};
    return CommandReducer{}.reduce({words, ranges}).front();
}

static void rejects(const CommandEvent& event, std::string_view reason) {
    try {
        resolve_raster(event, 32, 16);
    } catch (const Error& e) {
        require(e.offset == event.offset && e.reason == reason, "wrong raster diagnostic");
        return;
    }
    throw std::runtime_error("unsupported raster state accepted");
}

static void topology_changes() {
    // Establish the CX registers once. UC writes then change only the
    // primitive type or first vertex. Draw three inherits the line list.
    const Word pairs[]{
        0x10f, fp(16), 0x110, fp(16), 0x111, fp(-8), 0x112, fp(8),
        0x113, fp(1), 0x114, fp(0), 0x94, 0x80000000, 0x95, 0x00100020, 0x1e0, 0,
        0x242, 4, 0x242, 2, 0x24a, 24, 0x242, 4, 0x24a, 0
    };
    Snapshot ranges[]{{0x1000, {reinterpret_cast<const uint8_t*>(pairs), sizeof(pairs)}}};
    const Word words[]{
        0xc0039f00, 0x1000, 0, 0x80000000, 9,
        0xc0036400, 0x1048, 0, 0x80000000, 1, 0xc0012d00, 6, 2,
        0xc0036400, 0x1050, 0, 0x80000000, 1, 0xc0012d00, 24, 2,
        0xc0036400, 0x1058, 0, 0x80000000, 1, 0xc0012d00, 12, 2,
        0xc0036400, 0x1060, 0, 0x80000000, 2, 0xc0012d00, 6, 2
    };
    const auto events = CommandReducer{}.reduce_ordered({words, ranges}, 0x2000);
    auto raster = [&](size_t i) {
        return resolve_raster(std::get<CommandEvent>(events.at(i)), 32, 16);
    };
    const auto last = raster(3), tail = raster(2), stream = raster(1), first = raster(0);
    require(last.topology == PrimitiveTopology::triangle_list && first.topology == last.topology &&
            last.first_vertex == 0, "triangle state not restored");
    require(tail.topology == PrimitiveTopology::line_list && stream.topology == tail.topology &&
            tail.first_vertex == 24 && stream.vertex_count == 24 && tail.vertex_count == 12,
            "line state not inherited");

    rejects(reduce(0x94, 0x80000000, 2).back(), "unsupported_draw"); // three vertices
    for (Word type : {0u, 1u, 3u, 6u, 0x10002u})
        rejects(reduce(0x94, 0x80000000, type).back(), "unsupported_topology");
    auto invalid = [&](RasterState state, std::string_view reason) {
        try {
            validate_raster(state, 32, 16, 17);
        } catch (const Error& e) {
            require(e.reason == reason && e.offset == 17, "wrong list diagnostic");
            return;
        }
        throw std::runtime_error("invalid primitive list accepted");
    };
    auto bad = stream;
    for (Word count : {0u, 2u, 3u, 4u, 12u, 26u}) {
        bad.vertex_count = count;
        invalid(bad, "unsupported_draw");
    }
    bad = first;
    bad.topology = static_cast<PrimitiveTopology>(5);
    invalid(bad, "unsupported_topology");
}

static void generic_compiled_raster() {
    using enum BlendFactor;
    using enum BlendOperation;
    const auto destination_alpha_mask = resolve_raster(reduce(0x1e0, 0x61610607).back(), 32, 16,
                                                       WindowOffset::unknown, FramePolicy::generic);
    const auto modulation = resolve_raster(reduce(0x1e0, 0x61010008).back(), 32, 16,
                                           WindowOffset::unknown, FramePolicy::generic);
    require(destination_alpha_mask.blend_equations &&
            destination_alpha_mask.blend_equations->enabled &&
            destination_alpha_mask.blend_equations->color ==
                BlendEquation{one_minus_destination_alpha, destination_alpha, add} &&
            destination_alpha_mask.blend_equations->alpha == BlendEquation{one, one, maximum},
            "wrong separate-alpha blend for destination-alpha masking");
    require(modulation.blend_equations && modulation.blend_equations->enabled &&
            modulation.blend_equations->color == BlendEquation{destination_color, zero, add} &&
            modulation.blend_equations->alpha == BlendEquation{one, one, add},
            "wrong separate-alpha blend for destination-color modulation");
    const auto coupled = decode_blend_equations(0x40000504, 0);
    require(coupled.color == BlendEquation{source_alpha, one_minus_source_alpha, add} &&
            coupled.alpha == coupled.color, "alpha did not inherit the color blend equation");
    require(!decode_blend_equations(0x2000001f, 0).enabled, "disabled blend decoded ignored factors");
    rejects(reduce(0x1e0, 0x61610607).back(), "unsupported_blend");

    validate_primitive_list(PrimitiveTopology::triangle_list, 120, 984, 23, FramePolicy::generic);
    validate_primitive_list(PrimitiveTopology::triangle_list, 6, 2688, 24, FramePolicy::generic);
    const auto invalid_draw = [](Word count, Word first, FramePolicy policy) {
        try {
            validate_primitive_list(PrimitiveTopology::triangle_list, count, first, 25, policy);
        } catch (const Error& error) {
            require(error.reason == std::string_view("unsupported_draw") && error.offset == 25,
                    "incorrect draw-range diagnostic");
            return;
        }
        throw std::runtime_error("unsupported draw range accepted");
    };
    invalid_draw(120, 984, FramePolicy::profiled);
    invalid_draw(121, 984, FramePolicy::generic);
    invalid_draw(6, UINT32_MAX - 5, FramePolicy::generic);
    for (const Word control : {0x4000000du, 0x400000a0u, 0xc0000101u}) {
        try {
            (void)decode_blend_equations(control, 26);
        } catch (const Error& error) {
            require(error.reason == std::string_view("unsupported_blend") && error.offset == 26,
                    "incorrect blend diagnostic");
            continue;
        }
        throw std::runtime_error("unsupported generic blend accepted");
    }
}

int main() try {
    generic_compiled_raster();
    topology_changes();
    const auto full = resolve_raster(observed(0), 320, 180);
    require(full.scissor_width == 320 && full.scissor_height == 180, "incorrect window scissor");
    auto draws = reduce();
    const auto b = resolve_raster(draws.at(1), 32, 16);
    const auto a = resolve_raster(draws.at(0), 32, 16);
    require(a.x == 2 && a.y == 2 && a.width == 16 && a.height == 8, "wrong viewport");
    require(a.blend == BlendMode::source_over && b.blend == BlendMode::source_over && b.y == a.y, "lost inherited state");
    require(a.left == 0 && a.top == 0 && a.scissor_width == 32 && a.scissor_height == 16,
            "earlier scissor overwritten");
    require(b.left == 2 && b.top == 4 && b.scissor_width == 30 && b.scissor_height == 12,
            "incorrect exclusive scissor");
    require(resolve_raster(reduce(0x1e0, 0).back(), 32, 16).blend == BlendMode::disabled, "blend stayed on");
    const auto disabled = reduce(0x1e0, 0x25010504);
    require(resolve_raster(disabled.front(), 32, 16).blend == BlendMode::source_over &&
            resolve_raster(disabled.back(), 32, 16).blend == BlendMode::disabled,
            "clearing ENABLE changed the earlier draw or kept blending enabled");
    for (Word reserved : {0x2000u, 0x4000u, 0x8000u})
        rejects(reduce(0x1e0, 0x25010504 | reserved).back(), "unsupported_blend");
    require(full.blend == BlendMode::max_alpha, "wrong alpha operation");
    const auto additive = reduce(0x1e0, 0x61010104);
    require(resolve_raster(additive.back(), 32, 16).blend == BlendMode::additive &&
            resolve_raster(additive.front(), 32, 16).blend == BlendMode::source_over,
            "wrong additive state transition");
    for (Word changed : {0x61010105u, 0x61010504u, 0x61000104u, 0x61010100u})
        rejects(reduce(0x1e0, changed).back(), "unsupported_blend");
    const auto off = resolve_raster(reduce(0x1e0, 0x21010101).back(), 32, 16);
    require(off.blend == BlendMode::disabled, "disabled blend factors activated blending");
    for (Word changed : {0x61610505u, 0x61410504u, 0x65610504u, 0x61600504u})
        rejects(reduce(0x1e0, changed).back(), "unsupported_blend");
    rejects(reduce(0x94, 0).back(), "unknown_window_offset");
    rejects(observed(std::nullopt), "unknown_window_offset");
    rejects(observed(1), "unsupported_window_offset");
    const auto reset = resolve_raster(observed(std::nullopt), 320, 180,
                                      WindowOffset::verified_reset_zero);
    require(reset.scissor_width == 320 && reset.scissor_height == 180,
            "verified window reset lost the scissor");
    const auto ignored = resolve_raster(observed(42, 0x80000000), 320, 180);
    require(ignored.left == 0 && ignored.top == 0, "disabled window offset applied");
    try {
        resolve_raster(observed(0x10000), 320, 180, WindowOffset::verified_reset_zero);
        throw std::runtime_error("reset took precedence over an explicit offset");
    } catch (const Error& e) {
        require(std::string_view(e.reason) == "unsupported_window_offset", "wrong window diagnostic");
    }
    rejects(reduce(0x94, 0x80008000).back(), "unsupported_scissor");
    rejects(reduce(0x95, 0x80100020).back(), "unsupported_scissor");
    rejects(reduce(0x95, 0x00100021).back(), "unsupported_scissor");
    rejects(reduce(0x95, 0x00100000).back(), "unsupported_scissor");
    rejects(reduce(0x94, 0x80110002).back(), "unsupported_scissor");
    rejects(reduce(0x10f, fp(0)).back(), "unsupported_viewport");
    rejects(reduce(0x110, fp(30)).back(), "unsupported_viewport");
    rejects(reduce(0x111, fp(4)).back(), "unsupported_viewport");
    rejects(reduce(0x112, fp(1)).back(), "unsupported_viewport");
    rejects(reduce(0x113, fp(.5f)).back(), "unsupported_viewport");
    rejects(reduce(0x114, fp(1)).back(), "unsupported_viewport");
    for (Word i = 0x10f; i <= 0x114; ++i) {
        rejects(reduce(i, 0x7fc00000).back(), "unsupported_viewport");
        rejects(reduce(i, 0xff800000).back(), "unsupported_viewport");
    }
    rejects(reduce(0x1e0, 0x45010504).back(), "unsupported_blend");
    rejects(reduce(0x94, 0x80000000, 5).back(), "unsupported_topology");
    auto rectangle = draws.front();
    rectangle.count = 6;
    const auto six = resolve_raster(rectangle, 32, 16);
    require(six.blend == BlendMode::source_over && six.vertex_count == 6 && a.vertex_count == 3,
            "rectangle lost blend or count");
    rectangle.count = 24;
    require(resolve_raster(rectangle, 32, 16).vertex_count == 24, "lost streamed count");
    rectangle.count = 4;
    rejects(rectangle, "unsupported_draw");
    rejects({CommandKind::draw, 77, 3, {}}, "missing_register");
    rejects({CommandKind::dispatch, 16, 3, {}}, "unsupported_draw");
} catch (const Error& e) {
    std::cerr << e.reason << " at word " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
