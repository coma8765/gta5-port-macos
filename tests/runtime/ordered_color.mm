#include "ordered_color.hpp"
#include "scoped_video.hpp"
#include "../gpu/scoped_indexed.hpp"
#include "gpu/metal/color_pass.hpp"

#include <bit>
#include <iostream>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("ordered_color_dependency_failed");
}

struct Vertex {
    float u{}, v{}, scale_x{1}, scale_y{1}, aux[2]{}, x, y;
    uint32_t color{UINT32_MAX}, padding{};
};
static_assert(sizeof(Vertex) == 40);

auto bytes(const auto& value) {
    return std::bit_cast<std::array<uint8_t, sizeof(value)>>(value);
}

void exercise(id<MTLDevice> device, bool stale) {
    // Synthetic provider for the dispatch between the two Metal passes.
    // Input is BGRA, output is RGBA with the R and G channels exchanged.
    auto library = [device newLibraryWithSource:@R"(
        #include <metal_stdlib>
        using namespace metal;
        kernel void rotate(device uchar4* image [[buffer(0)]], uint at [[thread_position_in_grid]]) {
            image[at] = image[at].yzxw;
        }
    )" options:nil error:nil];
    auto kernel = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"rotate"]
                                                       error:nil];
    auto queue = [device newCommandQueue];
    constexpr size_t tile = 65536;
    auto buffer = [device newBufferWithLength:tile options:MTLResourceStorageModeShared];
    check(kernel && queue && buffer);

    auto engine = cpu::unicorn();
    constexpr uint64_t slot = 0x100000, base = 0x1000000, label = base + 256;
    constexpr uint64_t source = base + tile, sampled = source + tile, display = sampled + tile;
    engine->map(slot, 0x4000, 6);
    engine->protect_data(slot, 0x4000, 6);
    engine->write(slot, bytes(base));
    services::ScopedMap mappings;
    auto all = [](uint64_t, uint64_t) { return true; };
    check(!mappings.map(*engine, {.rdi=slot, .rsi=4*tile, .rdx=0x32, .rcx=0x10}, all, all));
    gpu::SubmissionCapture capture{};
    capture.origin = gpu::Origin::live;
    capture.queue_id = capture.sequence = 1;
    capture.submit_pc = 0x400000;
    capture.commands.address = base;
    capture.commands.words.resize(48, 0xffff1000);
    engine->write(base, {reinterpret_cast<const uint8_t*>(capture.commands.words.data()), 48*4});
    ScopedWriteSet journal(*engine, mappings, capture, base + 512);
    ScopedVideo video;
    QueueCompletion completions(2);
    const ScopedIndexedPlan plan{.handle=1, .index=1, .offscreen_draw=1, .offscreen_dispatch=12,
        .draws={24,30}, .effects={{SyncStep::acquire,6,4}, {SyncStep::acquire,18,4},
                                  {SyncStep::release,36,8,label,0,UINT64_MAX,true}}};
    auto hidden = [&] {
        check(!video.last_flip_ticks() && !video.retired_surface_sequence(1));
        for (uint64_t address : {source, sampled, display, label}) {
            std::array<uint8_t,4> pixel{};
            engine->read(address,pixel);
            check(pixel == std::array<uint8_t,4>{});
        }
    };

    const std::array<uint32_t,6> indices{0,1,2,2,1,3};
    const auto vertices = bytes(std::array{Vertex{.x=-1,.y=-1},Vertex{.x=1,.y=-1},
                                           Vertex{.x=-1,.y=1},Vertex{.x=1,.y=1}});
    const auto identity = bytes(std::array<float,16>{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1});
    const auto right = bytes(std::array<float,16>{.5f,0,0,0, 0,1,0,0, 0,0,1,0, .5f,0,0,1});
    const auto controls = bytes(std::array<float,4>{1,1,0,1});
    const std::array<uint8_t,4> red{255,0,0,255}, blue{0,0,255,255};
    std::array draws{gpu::ScopedIndexedDraw{indices,vertices,identity,controls,red},
                     gpu::ScopedIndexedDraw{indices,vertices,right,controls,blue}};
    std::vector<uint8_t> texture(tile);
    std::string order;
    auto work = [&](size_t offset) {
        hidden();
        if (offset == plan.offscreen_draw) {
            auto runs = gpu::prepare_indexed_runs(128,128,draws);
            runs->append(2);
            journal.stage_dense_image(source,runs->finish());
            order += 'D';
        } else {
            check(offset == plan.offscreen_dispatch);
            std::span image(static_cast<uint8_t*>(buffer.contents),tile);
            journal.read_ordered_image(source,image);
            auto commands = [queue commandBuffer];
            auto encoder = [commands computeCommandEncoder];
            [encoder setComputePipelineState:kernel];
            [encoder setBuffer:buffer offset:0 atIndex:0];
            [encoder dispatchThreads:MTLSizeMake(tile/4,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
            [encoder endEncoding];
            check(gpu::metal::complete(commands));
            journal.stage_dense_image(sampled,image);
            order += 'C';
        }
    };
    const auto surface = gpu::rgba_tiles(display,2,1);
    const auto linear = stage_ordered_color(plan,journal,surface,[&] {
        hidden();
        order += 'L';
        return uint64_t{77};
    },work,[&] {
        hidden();
        journal.read_ordered_image(sampled,texture);
        draws[0].rgba = std::span(texture).first(4);
        draws[1].rgba = std::span(texture).last(4);
        return gpu::prepare_indexed_runs(2,1,draws);
    },[&] { hidden(); order += 'D'; });
    const std::vector<uint8_t> expected{0,255,0,255, 255,0,0,255};
    check(linear == expected && order == "DCDL");
    hidden();
    if (stale) engine->write(display+tile-1,std::array<uint8_t,1>{1});
    try {
        video.complete_graphics(completions,plan,99,[&] {
            hidden();
            journal.commit();
            check(!video.last_flip_ticks());
            order += 'W';
        });
    } catch (const std::runtime_error& e) {
        if (!stale || std::string_view(e.what()) != "stale_scoped_write_target") throw;
        hidden();
        check(order == "DCDL" && !completions.reserve({},1).wait_ticket);
        return;
    }
    check(!stale && order == "DCDLW" && video.retired_surface_sequence(1) == 1 &&
          video.last_flip_ticks() == 99 && completions.reserve({},1).wait_ticket == 1);
    std::vector<uint8_t> actual(8);
    engine->read(display,actual);
    check(actual == expected);
    engine->read(label,actual);
    check(std::ranges::equal(actual,bytes(uint64_t{77})));
}
}

int main() try {
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device || !device.hasUnifiedMemory) return 77;
        exercise(device,true);
        exercise(device,false);
    }
} catch (const std::runtime_error& e) {
    std::cerr << e.what() << '\n';
    return std::string_view(e.what()) == "unicorn_host_cache_unavailable" ? 77 : 1;
}
