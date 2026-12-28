#import <Metal/Metal.h>
#include "realtime_light_mask.hpp"
#include "gpu/metal/metal_blend.hpp"
#include "alpha_fixture.hpp"
#include "batch_shaders.hpp"
#include "filter_fixture.hpp"

#include <array>
#include <initializer_list>
#include <span>

using namespace ps5::gpu;

static Snapshot program(Address entry, std::span<const Word> words) {
    return {entry, {reinterpret_cast<const uint8_t*>(words.data()), words.size_bytes()}};
}

static bool match_light_pass() {
    // Assembled from red_modulation.s with LLVM for gfx1010 wave64.
    constexpr std::array<Word, 40> shader{
        0xbe90047e, 0xbefe0a7e, 0xbe92047e, 0xbe9603ff, 0x3d800000,
        0xbe9703ff, 0x3e000000, 0xbe9803ff, 0x3ec00000, 0x7e000280,
        0xf0800108, 0x00400301, 0xbf8c3f70, 0x7c0c06ff, 0x3f200000,
        0x7c0c06f9, 0x06868218, 0x7c0c06f9, 0x06868017, 0x7c382cf9,
        0x86060003, 0xbf880001, 0x7e0002f2, 0xbefe0412, 0x08020103,
        0x40020101, 0x3e000000, 0x1e020300, 0x100402f9, 0x068626f0,
        0x5e000301, 0x06060501, 0xd51f0003, 0x42020501, 0xd52f0001,
        0x0201e503, 0xbefe0410, 0xf8001c0f, 0x00000100, 0xbf810000,
    };
    constexpr Word multiply = 0x61010008;
    const Snapshot memory[]{program(0x1000, shader), program(0x3000, shader)};
    for (Address address : {0x1000, 0x3000})
        if (!is_light_pass(15, multiply, address, memory)) return false;
    if (is_light_pass(14, multiply, 0x1000, memory) ||
        is_light_pass(15, 0x61610504, 0x1000, memory) ||
        is_light_pass(15, multiply, 0x1004, memory) ||
        is_light_pass(15, multiply, UINT64_MAX, memory)) return false;
    for (size_t n = 0; n < shader.size(); ++n)
        if (zero_red_exports_black(std::span(shader).first(n))) return false;
    const auto accepts = [&](size_t at, Word value) {
        auto code = shader;
        code[at] = value;
        return zero_red_exports_black(code);
    };
    return accepts(4, 0x3e800000) && accepts(22, 0x7e000280) &&
        !accepts(4, 0xbf000000) && !accepts(4, 0x7fc00000) && // negative or NaN cutoff
        !accepts(9, 0x7e0002f2) && !accepts(10, 0xf0800208) && // nonzero seed or green
        !accepts(11, 0x004003ff) && !accepts(11, 0x00410301) && !accepts(12, 0xbf800000) && // different resource or no wait
        !accepts(21, 0xbf880002) && !accepts(21, 0xbf88ffff) && // bad EXECZ targets
        !accepts(26, 0x7f800000) && !accepts(38, 0x101);
}

using Vertex = std::array<float, 8>;
constexpr Vertex tl{}, tr{8, 0, 32, 0}, br{8, 4, 32, 16}, bl{0, 4, 0, 16}, center{4, 2, 16, 8};
constexpr std::array quad{tl, tr, br, br, bl, tl};
constexpr std::array fan{tl, tr, center, br, tr, center, br, bl, center, tl, bl, center};
constexpr std::array tile{tl, tr, center};

static bool covers(std::span<const Vertex> mesh, LightCoverage required = LightCoverage::full,
                   RasterState raster = {0, 0, 8, 4, 0, 0, 8, 4}) {
    raster.vertex_count = Word(mesh.size());
    return light_coverage(required, raster, 8, 4, {8, 4}, {32, 16},
                          {0, sizeof(Vertex), raster.vertex_count,
                           {reinterpret_cast<const uint8_t*>(mesh.data()), mesh.size_bytes()}});
}

static bool check_geometry() {
    if (!covers(quad) || !covers(fan) || covers(tile) || !covers(tile, LightCoverage::tiles)) return false;
    // Same total area, but one half covered twice and the other omitted.
    if (covers(std::array{tl, tr, br, br, tr, tl})) return false;
    auto shifted = quad;
    ++shifted[1][2];
    if (covers(shifted)) return false;
    shifted[1][2] = NAN;
    if (covers(shifted) || covers(shifted, LightCoverage::tiles)) return false;
    RasterState clipped{0, 0, 8, 4, 0, 0, 7, 4};
    if (covers(quad, LightCoverage::full, clipped)) return false;
    clipped.scissor_width = 8;
    clipped.topology = PrimitiveTopology::line_list;
    return !covers(quad, LightCoverage::full, clipped) && !covers(tile, LightCoverage::tiles, clipped);
}

static bool check_draw_geometry() {
    const auto fp = [](float f) { return std::bit_cast<Word>(f); };
    const Word context[]{0x10f, fp(4), 0x110, fp(4), 0x111, fp(-2), 0x112, fp(2),
                         0x113, fp(1), 0x114, 0, 0x94, 0, 0x95, 0x40008, 0x1e0, 0};
    const Word config[]{0x242, 4, 0x24a, 1};
    const Word commands[]{
        0xc0039f00, 0x1000, 0, 0x80000000, 9,
        0xc0036400, 0x2000, 0, 0x80000000, 2,
        0xc00c7600, 0x8c, 0x3000, 0x100000, 1, 0x4dfac, 0x4000, 0x100000, 1, 0x4dfac,
        0x5000, 0, 0x6000, 0, 0xc0012d00, Word(fan.size()), 2};
    const Word viewport[]{fp(8), fp(4), 0, 0}, dimensions[]{32, 16, 0, 0};
    constexpr Word capacity = 1 + fan.size();
    const Word table[]{0x7000, 0x200000, capacity, 0x4dfac, 0x7010, 0x200000, capacity, 0x38fac};
    Word selectors[]{0, 1};
    // Only the active range is resident. The first record is never fetched.
    const Snapshot memory[]{program(0x1000, context), program(0x2000, config), program(0x3000, viewport),
                            program(0x4000, dimensions), program(0x5000, table), program(0x6000, selectors),
                            {0x7020, {reinterpret_cast<const uint8_t*>(fan.data()), sizeof(fan)}},
                            program(0x8000, batch_shaders::vertex)};
    const auto events = CommandReducer{}.reduce_ordered({commands, memory}, 0x9000, DrawSupport::mixed);
    const auto& draw = std::get<CommandEvent>(events.front());
    const auto valid = [&](Address entry, WindowOffset window = WindowOffset::verified_reset_zero) {
        return verify_light_geometry(LightCoverage::full, draw, rgba_tiles(0x20000, 8, 4), window, entry, memory);
    };
    if (!valid(0x8000) || valid(0x8004) || valid(0x8000, WindowOffset::unknown)) return false;
    selectors[1] = 0;
    return !valid(0x8000);
}

struct MaskFixture {
    const Snapshot memory[4]{
        program(0x1000, batch_shaders::mask),
        program(0x2000, batch_shaders::alpha_composite),
        program(0x3000, batch_shaders::horizontal_filter),
        program(0x4000, batch_shaders::vertical_filter),
    };
    const TiledSurface target = rgba_tiles(0x20000, 320, 180);
    const TiledSurface scratch = rgba_tiles(0x120000, 320, 180);
    const SurfaceState clear{target.address, 1, SurfaceWriter::clear, 20};
    const SurfaceState reset{scratch.address, 1, SurfaceWriter::clear, 65};
    const LightMaskPass tiles{target, clear, {target.address, 2, SurfaceWriter::draw, 40},
                              15, 15, 0x61610504, 0x1000, {}};
    const LightMaskPass assembly{target, tiles.after, {target.address, 3, SurfaceWriter::draw, 60},
                                 14, 15, 0x21010101, 0x2000, {}};
    const LightMaskPass missing{target, clear, {target.address, 2, SurfaceWriter::draw, 60},
                                14, 15, 0x21010101, 0x2000, {}};

    LightAction action(std::initializer_list<LightMaskPass> passes, SurfaceState sampled,
                       size_t partial = SIZE_MAX) const {
        size_t coverage = passes.size();
        const auto result = light_action(std::span(passes.begin(), passes.size()), sampled, memory,
            [&](SurfaceState s) { return s == clear || s == reset; },
            [&](size_t index, LightCoverage required) {
                if (index == partial || (passes.begin() + index)->entry == tiles.entry) return covers(tile, required);
                return covers(fan, required);
            }, &coverage);
        // The prepass belongs to the assembly, even when a filter follows it.
        if (result == LightAction::cover_tiles && coverage != 1) return LightAction::normal;
        return result;
    }

    bool check() const {
        using enum LightAction;
        if (action({missing}, missing.after) != preserve_rgb ||
            action({tiles, assembly}, assembly.after) != cover_tiles ||
            action({tiles}, tiles.after) != normal ||
            action({assembly}, assembly.after) != normal ||
            action({missing}, assembly.after) != normal ||
            action({}, clear) != normal) return false;
        if (light_action(std::array{missing}, missing.after, memory,
                         [](SurfaceState) { return false; },
                         [](size_t, LightCoverage) { return true; }) != normal) return false;
        // A different VGPR allocation still exports the same constant red.
        auto remapped = std::to_array(batch_shaders::alpha_composite);
        remapped[9] = 0x00c40704;
        remapped[15] = 0x5e000f01;
        const Snapshot variant[]{program(missing.entry, remapped)};
        const auto classify = [&] {
            return light_action(std::array{missing}, missing.after, variant,
                                [&](SurfaceState s) { return s == clear; },
                                [](size_t, LightCoverage mode) { return covers(quad, mode); });
        };
        if (classify() != preserve_rgb) return false;
        remapped[17] = 0x5e020880; // Red is now zero.
        if (classify() != normal) return false;
        for (auto a : {assembly, missing}) {
            const auto ordinary = [&](LightMaskPass pass) {
                return (a.before == clear ? action({pass}, pass.after) :
                        action({tiles, pass}, pass.after)) == normal;
            };
            auto changed = a;
            changed.target_mask = 15; // An explicit red write can mean a blackout.
            if (!ordinary(changed)) return false;
            changed = a;
            ++changed.before.version;
            if (!ordinary(changed)) return false;
            changed = a;
            changed.entry += 4;
            if (!ordinary(changed)) return false;
            changed = a;
            changed.blend = tiles.blend;
            if (!ordinary(changed)) return false;
            if (a.before != clear && action({tiles, a}, a.after, 1) != normal) return false;

            const LightMaskPass h{scratch, reset, {scratch.address, 2, SurfaceWriter::draw, 70},
                                  15, 15, 0x21010101, 0x3000, a.after};
            const LightMaskPass v{target, a.after, {target.address, a.after.version + 1, SurfaceWriter::draw, 80},
                                  15, 15, 0x21010101, 0x4000, h.after};
            const auto filtered = [&](LightMaskPass horizontal, LightMaskPass vertical) {
                return a.before == clear ? action({a, horizontal, vertical}, vertical.after) :
                                           action({tiles, a, horizontal, vertical}, vertical.after);
            };
            unsigned calls = 0;
            const auto plan = [&] {
                ++calls;
                return std::vector{filtered(h, v)};
            };
            const auto guest = color_actions(ColorWritePolicy::guest, plan);
            if (calls || guest(0) != normal) return false;
            const auto legacy = color_actions(ColorWritePolicy::legacy_lighting, plan);
            if (calls != 1 || legacy(0) != (a.before == clear ? preserve_rgb : cover_tiles)) return false;
            if (a.before == clear)
                for (size_t partial : {0, 1, 2})
                    if (action({a, h, v}, v.after, partial) != normal) return false;
            changed = h;
            changed.entry = v.entry;
            if (filtered(changed, v) != normal) return false;
            changed = h;
            changed.source.reset();
            if (filtered(changed, v) != normal) return false;
            changed = v;
            ++changed.source->version;
            if (filtered(h, changed) != normal) return false;
            changed = v;
            changed.before = clear;
            if (filtered(h, changed) != normal) return false;
        }
        auto t = tiles;
        t.entry = assembly.entry;
        if (action({t, assembly}, assembly.after) != normal) return false;
        t = tiles;
        t.shader_mask = 14;
        if (action({t, assembly}, assembly.after) != normal) return false;
        t = tiles;
        t.blend = assembly.blend;
        if (action({t, assembly}, assembly.after) != normal) return false;
        t = tiles;
        auto a = assembly;
        t.target.format = a.target.format = TiledPixelFormat::rg16_float;
        return action({t, a}, a.after) == normal;
    }
};

int main() {
    @autoreleasepool {
        if (!check_draw_geometry()) return 18;
        if (!check_geometry()) return 14;
        if (!match_light_pass()) return 1;
        const MaskFixture fixture;
        if (!fixture.check()) return 13;
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        id<MTLCommandQueue> queue = [device newCommandQueue];
        auto descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
            width:1 height:1 mipmapped:NO];
        descriptor.storageMode = MTLStorageModeShared;
        descriptor.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        auto mask = [device newTextureWithDescriptor:descriptor];
        if (!queue || !mask) return 2;
        auto scene = [device newTextureWithDescriptor:descriptor];
        auto library = [device newLibraryWithSource:@R"metal(
            #include <metal_stdlib>
            using namespace metal;
            vertex float4 cover(uint i [[vertex_id]]) {
                constexpr float2 p[] = {{-1,-1}, {3,-1}, {-1,3}};
                return float4(p[i % 3], 0, 1);
            }
            fragment float4 assemble() { return float4(1, 0, 0, 1); }
            fragment float4 illuminate(texture2d<float, access::read> mask [[texture(0)]]) {
                return float4(float3(mask.read(uint2(0)).r), 1);
            }
        )metal" options:nil error:nullptr];
        if (!scene || !library) return 9;
        auto pipeline = [MTLRenderPipelineDescriptor new];
        pipeline.vertexFunction = [library newFunctionWithName:@"cover"];
        pipeline.fragmentFunction = [library newFunctionWithName:@"illuminate"];
        pipeline.colorAttachments[0].pixelFormat = scene.pixelFormat;
        configure_blend(pipeline.colorAttachments[0], decode_blend_equations(0x61010008, 0));
        pipeline.colorAttachments[0].writeMask = MTLColorWriteMaskAll;
        auto normal = [device newRenderPipelineStateWithDescriptor:pipeline error:nullptr];
        pipeline.colorAttachments[0].writeMask = MTLColorWriteMaskAlpha;
        auto alpha = [device newRenderPipelineStateWithDescriptor:pipeline error:nullptr];
        if (!normal || !alpha) return 10;
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = scene;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(37.0/255, 89.0/255, 173.0/255, 0);
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;

        pipeline.fragmentFunction = [library newFunctionWithName:@"assemble"];
        // The assembly exports one in red, but the guest stores only GBA.
        configure_blend(pipeline.colorAttachments[0], decode_blend_equations(0x21010101, 0));
        pipeline.colorAttachments[0].writeMask = MTLColorWriteMaskGreen | MTLColorWriteMaskBlue | MTLColorWriteMaskAlpha;
        auto assembly = [device newRenderPipelineStateWithDescriptor:pipeline error:nullptr];
        if (!assembly) return 19;
        configure_mask_coverage(pipeline.colorAttachments[0]);
        auto coverage = [device newRenderPipelineStateWithDescriptor:pipeline error:nullptr];
        if (!coverage) return 14;
        // Red zero can mean either an omitted tile or a deliberately black
        // tile. Only the former is transparent. GBA must survive this pass.
        using Pixel = std::array<uint8_t, 4>;
        for (Pixel input : {Pixel{0, 89, 173, 0}, Pixel{0, 89, 173, 255}, Pixel{106, 89, 173, 255}}) {
            pass.colorAttachments[0].clearColor = MTLClearColorMake(input[0]/255., input[1]/255.,
                                                                   input[2]/255., input[3]/255.);
            auto commands = [queue commandBuffer];
            auto render = [commands renderCommandEncoderWithDescriptor:pass];
            if (!render) return 15;
            [render setRenderPipelineState:coverage];
            [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [render endEncoding];
            [commands commit];
            [commands waitUntilCompleted];
            if (commands.status != MTLCommandBufferStatusCompleted) return 16;
            Pixel actual{};
            [scene getBytes:actual.data() bytesPerRow:4 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
            if (!input[3]) input[0] = 255;
            if (actual != input) return 17;
        }
        pass.colorAttachments[0].clearColor = MTLClearColorMake(37.0/255, 89.0/255, 173.0/255, 0);

        const auto legacy = [&] {
            return std::vector{fixture.action({fixture.missing}, fixture.missing.after),
                               fixture.action({fixture.tiles, fixture.assembly}, fixture.assembly.after)};
        };
        const auto guest = color_actions(ColorWritePolicy::guest, legacy);
        const auto compat = color_actions(ColorWritePolicy::legacy_lighting, legacy);
        // One packed RGBA8 word per pixel. Both forms of intentional black
        // must extinguish the scene even when the assembly exports red one.
        constexpr Pixel lit{37, 89, 173, 255}, dark{0, 0, 0, 255};
        struct Case { LightAction action; Word packed; Pixel expected; };
        for (const auto& test : {Case{guest(0), 0x00ffffff, lit},
                                 Case{guest(0), 0xff000000, dark},
                                 Case{guest(0), 0, dark},
                                 Case{guest(1), 0, dark},
                                 Case{compat(0), 0, lit},
                                 Case{compat(1), 0xff000055, {12, 30, 58, 255}},
                                 Case{compat(1), 0xff000000, dark}}) {
            auto commands = [queue commandBuffer];
            auto producer = [MTLRenderPassDescriptor renderPassDescriptor];
            producer.colorAttachments[0].texture = mask;
            producer.colorAttachments[0].loadAction = MTLLoadActionClear;
            producer.colorAttachments[0].storeAction = MTLStoreActionStore;
            const auto channel = [&](unsigned i) { return ((test.packed >> (8*i)) & 255) / 255.; };
            producer.colorAttachments[0].clearColor = MTLClearColorMake(channel(0), channel(1), channel(2), channel(3));
            auto writer = [commands renderCommandEncoderWithDescriptor:producer];
            if (!writer) return 3;
            if (test.action == LightAction::cover_tiles) {
                [writer setRenderPipelineState:coverage];
                [writer drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
            [writer setRenderPipelineState:assembly];
            [writer drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [writer endEncoding];
            auto render = [commands renderCommandEncoderWithDescriptor:pass];
            if (!render) return 11;
            [render setRenderPipelineState:(test.action == LightAction::preserve_rgb ? alpha : normal)];
            [render setFragmentTexture:mask atIndex:0];
            [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [render endEncoding];
            [commands commit];
            [commands waitUntilCompleted];
            if (commands.status != MTLCommandBufferStatusCompleted) return 6;
            Pixel pixel{};
            [scene getBytes:pixel.data() bytesPerRow:4 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
            if (pixel != test.expected) return 12;
        }
    }
    return 0;
}
