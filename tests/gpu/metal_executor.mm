#include "gpu/metal/executor.hpp"
#include "observed_fixture.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {
using namespace ps5::gpu::metal;
using namespace std::chrono_literals;

void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

struct Result {
    Ticket ticket;
    id<MTLTexture> texture;
    double seconds;
    NSError* error;
};

struct Delivery {
    std::shared_ptr<std::promise<Result>> promise = std::make_shared<std::promise<Result>>();
    std::future<Result> future = promise->get_future();

    Executor::Completion callback() const {
        auto output = promise;
        return ^(Ticket t, id<MTLTexture> texture, double seconds, NSError* error) {
            output->set_value({t, texture, seconds, error});
        };
    }

    id<MTLTexture> receive(Reservation r, id<MTLDevice> device) {
        check(r.status == Admission::accepted, "missing admission");
        check(future.wait_for(10s) == std::future_status::ready, "missing delivery");
        const auto result = future.get();
        check(result.ticket == r.ticket && !result.error, "wrong ticket or GPU error");
        check(std::isfinite(result.seconds) && result.seconds >= 0, "invalid timing");
        check(result.texture.device == device && result.texture.pixelFormat == MTLPixelFormatRGBA8Unorm,
              "unexpected device or pixel format");
        return result.texture;
    }
};

// Only the test consumer reads back. Check the entire target even on reuse.
void pixels(id<MTLTexture> texture, uint32_t expected) {
    check(texture.width == 320 && texture.height == 180, "unexpected dimensions");
    std::vector<uint32_t> data(320 * 180);
    [texture getBytes:data.data() bytesPerRow:320 * 4 fromRegion:MTLRegionMake2D(0,0,320,180)
            mipmapLevel:0];
    for (auto pixel : data) check(pixel == expected, "unexpected texture contents");
}

void exercise(id<MTLDevice> device) {
    const ObservedBatch red(observed_fixture());
    // Vary only the first dispatch's four RGBA words, preserving cache keys.
    auto recolored = observed_fixture();
    std::ranges::replace(recolored.commands.words, 0xff0000ffu, 0xff00ff00u);
    const ObservedBatch green(recolored);
    Executor executor(device, 1);
    Delivery first, second, third;
    check(executor.capacity() == 2 && !executor.stopped(), "wrong initial state");
    check(executor.submit(0, red, first.callback()).status == Admission::invalid_sequence,
          "accepted sequence zero");

    // This amplitude only fails validation inside the renderer after admission.
    auto broken = observed_fixture();
    for (auto& r : broken.resources)
        if (r.address == 0x16000) std::fill(r.bytes.begin(), r.bytes.end(), 0);
    const ObservedBatch invalid(broken);
    try {
        executor.submit(1, invalid, first.callback());
        throw std::runtime_error("encoded zero amplitude");
    } catch (const ps5::gpu::Error& e) {
        check(std::string_view(e.reason) == "invalid_modulation_parameters", "wrong validation error");
    }
    check(executor.occupancy() == 0, "encoding failure leaked reservation");
    const auto a = executor.submit(1, red, first.callback());
    const auto b = executor.submit(2, red, second.callback());
    check(executor.occupancy() == 2 && executor.peak() == 2, "wrong occupancy");
    check(executor.submit(3, green, third.callback()).status == Admission::busy &&
          executor.stalls() == 1, "overwrote leased texture");
    auto held = first.receive(a, device);
    auto next = second.receive(b, device);
    check(held != next, "two leases alias");
    pixels(held, 0xff0000ff);
    pixels(next, 0xff0000ff);
    const auto cold = executor.stats();
    check(cold.translations == 4 && cold.textures == 8 && cold.render_pipelines == 6 &&
          cold.retained_bytes > 0, "incomplete per-slot accounting");
    check(!executor.retire({2, b.ticket.sequence, b.ticket.slot, b.ticket.generation}),
          "accepted another session");
    check(executor.retire(b.ticket) && !executor.retire(b.ticket), "duplicate retirement");
    const auto c = executor.submit(3, green, third.callback());
    executor.stop();
    executor.stop();
    check(executor.stopped() && executor.submit(4, green, third.callback()).status == Admission::stopped,
          "admitted work after stop");
    auto reused = third.receive(c, device);
    check(c.ticket.slot == b.ticket.slot && c.ticket.generation > b.ticket.generation &&
          !executor.retire(b.ticket), "stale retirement");
    pixels(reused, 0xff00ff00);
    const auto warm = executor.stats();
    check(warm.translations == cold.translations && warm.textures == cold.textures &&
          warm.render_pipelines == cold.render_pipelines && warm.retained_bytes == cold.retained_bytes &&
          warm.texture_hits == cold.texture_hits + 4 && warm.render_hits == cold.render_hits + 3,
          "missed warm slot resources");
    pixels(held, 0xff0000ff);
    check(executor.retire(c.ticket) && executor.retire(a.ticket) && executor.occupancy() == 0,
          "failed to drain stopped session");

    // A completion is allowed to call the consumer release path directly.
    auto restart = std::make_shared<Executor>(device, 2, 1);
    auto done = std::make_shared<std::promise<bool>>();
    auto retired = done->get_future();
    auto result = restart->submit(1, red, ^(Ticket ticket, id<MTLTexture> texture, double, NSError* error) {
        done->set_value(!error && texture && !restart->retire(a.ticket) && restart->retire(ticket));
    });
    check(result.status == Admission::accepted && retired.wait_for(10s) == std::future_status::ready &&
          retired.get() && !restart->occupancy(), "reentrant retirement failed");

    Delivery detached;
    Reservation last{};
    {
        Executor temporary(device, 3, 3);
        last = temporary.submit(1, ObservedBatch(observed_fixture(true)), detached.callback());
    }
    pixels(detached.receive(last, device), 0);
}
}

int main() try {
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        exercise(device);
    }
} catch (const ps5::gpu::Error& e) {
    std::cerr << e.reason << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
