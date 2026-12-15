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

static void rejects(const CommandEvent& event, std::string_view reason) {
    try {
        resolve_raster(event, 32, 16);
    } catch (const Error& e) {
        require(e.offset == event.offset && e.reason == reason, "wrong raster diagnostic");
        return;
    }
    throw std::runtime_error("unsupported raster state accepted");
}

int main() try {
    auto draws = reduce();
    const auto b = resolve_raster(draws.at(1), 32, 16);
    const auto a = resolve_raster(draws.at(0), 32, 16);
    require(a.x == 2 && a.y == 2 && a.width == 16 && a.height == 8, "wrong viewport");
    require(a.source_over && b.source_over && b.y == a.y, "lost inherited state");
    require(a.left == 0 && a.top == 0 && a.scissor_width == 32 && a.scissor_height == 16,
            "earlier scissor overwritten");
    require(b.left == 2 && b.top == 4 && b.scissor_width == 30 && b.scissor_height == 12,
            "incorrect exclusive scissor");
    require(!resolve_raster(reduce(0x1e0, 0).back(), 32, 16).source_over, "blend stayed on");
    const auto disabled = reduce(0x1e0, 0x25010504);
    require(resolve_raster(disabled.front(), 32, 16).source_over &&
            !resolve_raster(disabled.back(), 32, 16).source_over,
            "clearing ENABLE changed the earlier draw or kept blending enabled");
    for (Word reserved : {0x2000u, 0x4000u, 0x8000u})
        rejects(reduce(0x1e0, 0x25010504 | reserved).back(), "unsupported_blend");
    rejects(reduce(0x94, 0).back(), "unsupported_scissor");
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
    require(six.source_over && six.vertex_count == 6 && a.vertex_count == 3,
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
