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
            auto runs = gpu::prepare_indexed_runs(128,128,draws,std::nullopt);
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
    // No known CMASK interpretation. The ordered producer supplies the
    // opaque sample before the first draw, so the prior color is unobservable.
    engine->write(base+4096,std::array<uint8_t,1>{0xa7});
    const auto surface = gpu::rgba_tiles(display,2,1);
    IndexedDispatchAudit audit;
    const auto linear = stage_ordered_color(plan,journal,surface,[&] {
        hidden();
        order += 'L';
        return uint64_t{77};
    },work,[&](auto original) {
        hidden();
        journal.read_ordered_image(sampled,texture);
        draws[0].rgba = std::span(texture).first(4);
        draws[1].rgba = std::span(texture).last(4);
        order += 'D';
        return prepare_indexed_display(journal,surface,original,base+4096,4096,draws);
    }, &audit);
    check(!audit.specialized_attempts);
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
        std::array<uint8_t,1> mask{};
        engine->read(base+4096,mask);
        check(mask.front() == 0xa7);
        check(order == "DCDL" && !completions.reserve({},1).wait_ticket);
        return;
    }
    check(!stale && order == "DCDLW" && video.retired_surface_sequence(1) == 1 &&
          video.last_flip_ticks() == 99 && completions.reserve({},1).wait_ticket == 1);
    std::vector<uint8_t> actual(8);
    engine->read(display,actual);
    check(actual == expected);
    std::vector<uint8_t> mask(4096);
    engine->read(base+4096,mask);
    check(std::ranges::all_of(mask, [](auto b) { return b == 0xff; }));
    engine->read(label,actual);
    check(std::ranges::equal(actual,bytes(uint64_t{77})));

    // A new submission covers only the right half. CMASK chooses between
    // the preceding tiled BGRA (including alpha) and a zero clear. Check
    // a swizzled row and the padding outside the active rectangle.
    const auto partial = gpu::rgba_tiles(display,8,3);
    const auto pixel = gpu::guest_surface_offset(partial,2,2);
    const auto touched = gpu::guest_surface_offset(partial,6,2);
    const std::array<uint8_t,4> prior{99,42,27,63};
    const ScopedIndexedPlan next{.handle=1,.draws={24}};
    // A second full draw cannot establish coverage for the first. Even
    // a uniform unknown byte cannot be interpreted as clear or preserve.
    {
        const std::vector<uint8_t> unknown(4096,0x31);
        engine->write(base+4096,unknown);
        ScopedWriteSet rejected(*engine,mappings,capture,base+512);
        const std::array reversed{draws.back(),draws.front()};
        const ScopedIndexedPlan pair{.handle=1,.draws={24,30}};
        try {
            (void)stage_ordered_color(pair,rejected,partial,[] { return uint64_t{}; },
                [](size_t) { check(false); }, [&](auto original) {
                    return prepare_indexed_display(rejected,partial,original,base+4096,4096,reversed);
                }, &audit);
            check(false);
        } catch (const std::runtime_error& e) {
            check(std::string_view(e.what()) == "incomplete_indexed_coverage");
        }
        try { rejected.commit(); check(false); }
        catch (const std::runtime_error& e) {
            check(std::string_view(e.what()) == "incomplete_scoped_attachment");
        }
        engine->read(base+4096,mask);
        check(mask == unknown);
    }
    for (int mode : {0,1,2}) {
        const bool load = mode != 0;
        const bool changed = mode == 2;
        std::vector<uint8_t> tiled(tile,0x91);
        std::ranges::copy(prior,tiled.begin()+pixel);
        engine->write(display,tiled);
        engine->write(base+4096,std::vector<uint8_t>(4096,load ? 0xff : 0));
        ScopedWriteSet update(*engine,mappings,capture,base+512);
        const auto rows = stage_ordered_color(next,update,partial,[] { return uint64_t{}; },
            [](size_t) { check(false); }, [&](auto original) {
                return prepare_indexed_display(update,partial,original,base+4096,4096,
                                               std::span(draws).last(1));
            });
        const auto untouched = load ? prior : std::array<uint8_t,4>{};
        check(std::ranges::equal(std::span(rows).subspan((2*8+2)*4,4),untouched));
        if (changed) engine->write(display+pixel,std::array<uint8_t,1>{0});
        try { update.commit(); check(!changed); }
        catch (const std::runtime_error& e) {
            check(changed && std::string_view(e.what()) == "stale_scoped_write_target");
        }
        engine->read(display,tiled);
        if (changed) check(!tiled[pixel] && tiled[touched] == 0x91);
        else {
            check(std::ranges::equal(std::span(tiled).subspan(pixel,4),untouched));
            check(std::ranges::equal(std::span(tiled).subspan(touched,4),std::span(expected).last(4)));
        }
        check(tiled.back() == 0x91);
    }

    // The prefix changes the pending CMASK from clear to preserve. Both
    // display draws cover only the right half and straddle a timestamp.
    capture.commands.words.resize(54,0xffff1000);
    engine->write(base,{reinterpret_cast<const uint8_t*>(capture.commands.words.data()),54*4});
    const ScopedIndexedPlan mixed{.handle=1, .dispatches={1}, .draws={6,11,28,41},
        .pre_wait_count=2, .render_wait=16,
        .effects={{SyncStep::release,20,8,label+8,0,UINT64_MAX,true},
                  {SyncStep::release,33,8,label+16,0,UINT64_MAX,true},
                  {SyncStep::release,46,8,label+24,0,UINT64_MAX,true}}};
    std::vector<uint8_t> original_tile(tile,0x91);
    std::ranges::copy(prior,original_tile.begin()+pixel);
    engine->write(display,original_tile);
    const std::vector<uint8_t> cleared(4096), expanded(4096,0xff);
    engine->write(base+4096,cleared);
    // The ordinary entry point still requires a single attachment mode.
    ScopedWriteSet ordinary(*engine,mappings,capture,base+512);
    try {
        (void)stage_ordered_color(mixed,ordinary,partial,[] { check(false); return 0ull; },
            [](size_t) { check(false); }, [](auto) -> std::unique_ptr<gpu::metal::OrderedRuns> {
                throw std::runtime_error("unexpected_display_prepare");
            }, &audit);
        check(false);
    } catch (const std::runtime_error& e) {
        check(std::string_view(e.what()) == "invalid_scoped_operation_order" && !ordinary.size());
    }
    const std::array suffix{draws.back(),draws.back()};
    for (bool fail : {true,false}) {
        ScopedWriteSet pending(*engine,mappings,capture,base+512);
        std::string trace;
        unsigned ticks = 0;
        auto clock = [&] {
            check(pending.size() == 1 + 2*ticks);
            trace += 'T';
            if (++ticks == 3 && fail) throw std::runtime_error("late_timestamp_failure");
            return uint64_t{100} + ticks;
        };
        auto dispatch = [&](size_t at) {
            check(at == 1 && trace.empty());
            trace += 'C';
        };
        auto prefix = [&](auto offsets) {
            check(trace == "C" && std::ranges::equal(offsets,std::array{6u,11u}));
            pending.stage(base+4096,expanded);
            trace += 'O';
        };
        auto prepare = [&](auto original, auto offsets) {
            check(trace == "COT" && std::ranges::equal(original,original_tile) &&
                  std::ranges::equal(offsets,std::array{28u,41u}));
            trace += 'P';
            return prepare_indexed_display(pending,partial,original,base+4096,4096,suffix);
        };
        try {
            const auto rows = stage_ordered_color(mixed,pending,partial,clock,dispatch,prefix,prepare,&audit);
            check(!fail && std::ranges::equal(std::span(rows).subspan((2*8+2)*4,4),prior));
        } catch (const std::runtime_error& e) {
            if (!fail || std::string_view(e.what()) != "late_timestamp_failure") throw;
            try { pending.commit(); check(false); }
            catch (const std::runtime_error& closed) {
                check(std::string_view(closed.what()) == "closed_scoped_write_set");
            }
        }
        check(trace == "COTPTT" && !audit.specialized_attempts);
        std::vector<uint8_t> tiled(tile);
        std::array<uint8_t,24> stamps{};
        engine->read(label+8,stamps);
        engine->read(display,tiled);
        engine->read(base+4096,mask);
        check(stamps == std::array<uint8_t,24>{} && tiled == original_tile && mask == cleared);
        if (fail) continue;
        pending.commit();
        engine->read(label+8,stamps);
        engine->read(display,tiled);
        engine->read(base+4096,mask);
        check(stamps == bytes(std::array<uint64_t,3>{101,102,103}) && mask == expanded &&
              std::ranges::equal(std::span(tiled).subspan(pixel,4),prior) && tiled.back() == 0x91 &&
              std::ranges::equal(std::span(tiled).subspan(touched,4),std::span(expected).last(4)));
    }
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
