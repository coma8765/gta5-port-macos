#include "gpu/metal/ordered_passes.hpp"

#include <bit>
#include <stdexcept>
#include <string>

using namespace ps5::gpu;
using namespace ps5::gpu::metal;

int main() {
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device || !device.hasUnifiedMemory) return 77;
        auto queue = [device newCommandQueue];
        auto source = @R"(
            #include <metal_stdlib>
            using namespace metal;
            vertex float4 position_vs(uint i [[vertex_id]], constant float2* p [[buffer(0)]],
                                      constant float& scale [[buffer(1)]]) {
                return float4(p[i] * scale, 0, 1);
            }
            fragment float4 copy_fs(texture2d<float, access::read> image [[texture(0)]]) {
                return image.read(uint2(0)).gbra;
            }
        )";
        NSError* error = nil;
        auto library = [device newLibraryWithSource:source options:nil error:&error];
        if (!library) throw std::runtime_error(error.localizedDescription.UTF8String);
        auto desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [library newFunctionWithName:@"position_vs"];
        desc.fragmentFunction = [library newFunctionWithName:@"copy_fs"];
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        auto pipeline = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!pipeline) throw std::runtime_error(error.localizedDescription.UTF8String);

        auto texture = [&] {
            return color_texture(device, MTLPixelFormatRGBA8Unorm, 2, 1,
                                 MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        };
        auto seed = texture(), a = texture(), b = texture();
        const std::array<uint8_t, 8> red{255,0,0,255, 255,0,0,255};
        if (!upload_color8(seed, 0, red, 8)) return 1;
        ColorStreams streams;
        OrderedPasses passes([queue commandBuffer], streams);
        const auto vertices = std::bit_cast<std::array<uint8_t, 32>>(
            std::array{-1.f,-1.f, 3.f,-1.f, -1.f,3.f, 3.f,-1.f});
        // The indexed stream's first three vertices form a degenerate triangle.
        const auto indexed = std::bit_cast<std::array<uint8_t, 32>>(
            std::array{-1.f,-1.f, -1.f,-1.f, -1.f,3.f, 3.f,-1.f});
        const std::array<uint32_t, 3> indices{0,3,2};
        RasterState raster{0,0,2,1, 0,0,2,1};
        const float scale = 1;
        Bindings bind{};
        bind.vertex = {&scale, sizeof(scale)};
        bind.images[0] = a;
        if (passes.draw({a, pipeline, MTLLoadActionClear, raster, bind, vertices, {}}))
            throw std::runtime_error("accepted attachment feedback");

        bind.images[0] = seed;
        bind.fragments[0] = {nullptr, 4};
        if (passes.draw({a, pipeline, MTLLoadActionClear, raster, bind, vertices}))
            throw std::runtime_error("accepted missing uniform");
        bind.fragments[0] = {};
        if (passes.draw({a, pipeline, MTLLoadActionClear, raster, bind, indexed,
                         std::span(indices).first(2)}))
            throw std::runtime_error("accepted incomplete index stream");

        struct Group { size_t prior_draws; };
        const std::vector<Group> groups{{0}, {2}, {3}};
        std::string order;
        auto fill = [&](const Group& group, size_t i) {
            order += 'F';
            return group.prior_draws == i ? 0 : 1;
        };
        if (passes.execute(3, groups, fill, [&](size_t) { order += 'D'; return 9; }) != 9 ||
            order != "FD")
            throw std::runtime_error("failed draw did not stop execution");
        order.clear();
        auto draw = [&](size_t i) {
            order += 'D';
            // Preserve B's sample of the first A, then overwrite only A's right pixel.
            bind.images[0] = i == 0 ? seed : i == 1 ? a : b;
            if (i == 1)
                return passes.draw({b, pipeline, MTLLoadActionClear, raster, bind, indexed, indices}) ? 0 : 1;
            if (i == 2) raster.left = raster.scissor_width = 1;
            return passes.draw({a, pipeline, i ? MTLLoadActionLoad : MTLLoadActionClear,
                                raster, bind, vertices, {}}) ? 0 : 1;
        };
        if (passes.execute(3, groups, fill, draw) || order != "FDDFDF" || !complete(passes.commands))
            throw std::runtime_error("ordered execution failed");
        if (read_color8(a) != std::vector<uint8_t>{0,0,255,255, 255,0,0,255} ||
            read_color8(b) != std::vector<uint8_t>{0,255,0,255, 0,255,0,255})
            throw std::runtime_error("incorrect attachment versions");

        // A dispatch boundary splits the draw stream. The overlay must load
        // the first draw's left pixel and replace only the right pixel.
        const std::array overlay{false, true};
        const std::span<const bool> layers = overlay;
        unsigned encoded = 0, checked = 0;
        auto encode = [&](OrderedPasses& batch, id<MTLTexture> target, bool right, MTLLoadAction load) {
            ++encoded;
            if (load != (right ? MTLLoadActionLoad : MTLLoadActionClear))
                throw std::runtime_error("incorrect split load action");
            RasterState state{0,0,2,1, 0,0,2,1};
            if (right) state.left = state.scissor_width = 1;
            bind.images[0] = right ? b : seed;
            if (!batch.draw({target, pipeline, load, state, bind, indexed, indices}))
                throw std::runtime_error("split indexed draw failed");
        };
        auto check_base = [&](std::span<const uint8_t> pixels) {
            ++checked;
            if (!std::ranges::equal(pixels, std::array<uint8_t,8>{0,0,255,255, 0,0,255,255}))
                throw std::runtime_error("incorrect split base");
        };
        OrderedColorLayers split(queue, MTLPixelFormatRGBA8Unorm, 2, 1);
        split.append(layers.first(1), encode, check_base);
        split.append(layers.last(1), encode, check_base);
        if (split.finish() != read_color8(a) || checked != 1 || encoded != 2)
            throw std::runtime_error("split indexed result mismatch");

        auto must_reject = [](auto attempt) {
            try { attempt(); }
            catch (const std::exception&) { return; }
            throw std::runtime_error("accepted invalid layer state");
        };
        OrderedColorLayers empty(queue, MTLPixelFormatRGBA8Unorm, 2, 1);
        must_reject([&] { (void)empty.finish(); });

        OrderedColorLayers failed(queue, MTLPixelFormatRGBA8Unorm, 2, 1);
        encoded = 0;
        struct Rejected {};
        try {
            failed.append(layers, encode, [](auto&&) { throw Rejected{}; });
            throw std::runtime_error("ignored base failure");
        } catch (const Rejected&) {}
        must_reject([&] { failed.append(layers.first(1), encode, check_base); });
        must_reject([&] { (void)failed.finish(); });
        if (encoded != 1) throw std::runtime_error("encoded after base failure");
    }
}
