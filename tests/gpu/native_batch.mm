#include "observed_batch.hpp"
#include "observed_fixture.hpp"

#include <algorithm>
#include <cmath>
#include <future>
#include <iostream>
#include <stdexcept>

namespace {
void check(bool ok, const char *why) {
    if (!ok) throw std::runtime_error(why);
}

struct Result {
    uint64_t token;
    id<MTLTexture> texture;
    double seconds;
    NSError *error;
};

using Promise = std::promise<Result>;
BatchRenderer::Completion callback(std::shared_ptr<Promise> promise) {
    return ^(uint64_t token, id<MTLTexture> texture, double seconds, NSError *error) {
        promise->set_value(Result{token, texture, seconds, error});
    };
}

id<MTLTexture> inspect(const std::shared_ptr<Promise>& promise, uint64_t expected,
                       id<MTLDevice> device, uint32_t pixel) {
    auto future = promise->get_future();
    check(future.wait_for(std::chrono::seconds(10)) == std::future_status::ready, "missing completion");
    auto result = future.get();
    auto texture = result.texture;
    check(!result.error && texture && texture.device == device, "failed or wrong device");
    check(result.token == expected, "stale token");
    check(std::isfinite(result.seconds) && result.seconds >= 0, "invalid GPU timing");
    check(texture.width == 320 && texture.height == 180 && texture.pixelFormat == MTLPixelFormatRGBA8Unorm,
          "wrong output texture");
    // Only this test reads pixels back. The production path retains the texture.
    std::vector<uint32_t> pixels(texture.width * texture.height);
    [texture getBytes:pixels.data() bytesPerRow:4 * texture.width
           fromRegion:MTLRegionMake2D(0, 0, texture.width, texture.height) mipmapLevel:0];
    check(std::ranges::all_of(pixels, [&](auto color) { return color == pixel; }), "unexpected pixels");
    return texture;
}

int run() {
    auto device = MTLCreateSystemDefaultDevice();
    if (!device) return 77;
    BatchRenderer renderer(device);
    auto first = std::make_shared<Promise>();
    // Rejected input must not consume the token, publish a callback, or
    // permit a retirement before any successful submission.
    try {
        renderer.submit({}, {}, 0, nullptr, 7, callback(first));
        throw std::runtime_error("bypassed batch plan");
    } catch (const ps5::gpu::Error& error) {
        check(std::string_view(error.reason) == "invalid_batch_size", "wrong validation error");
    }
    check(!renderer.retire(7), "retired failed submission");
    check(ObservedBatch(observed_fixture()).submit(renderer, 7, callback(first)) == 0,
          "native submission rejected");
    ObservedBatch next(observed_fixture(true));
    auto second = std::make_shared<Promise>();
    check(next.submit(renderer, 8, callback(second)) != 0, "overwrote leased texture");
    auto texture = inspect(first, 7, device, 0xff0000ff);
    check(!renderer.retire(8), "retired wrong token");
    std::vector<uint8_t> out{42};
    check(next.run(renderer, out) != 0 && out == std::vector<uint8_t>{42}, "synchronous alias");
    check(next.submit(renderer, 8, callback(second)) != 0, "GPU completion retired lease");
    check(renderer.retire(7) && !renderer.retire(7), "duplicate retirement");
    check(next.submit(renderer, 7, callback(second)) != 0, "replayed token");
    check(next.submit(renderer, 0, callback(second)) != 0, "zero token");
    check(next.submit(renderer, 8, nil) != 0, "missing callback");
    check(next.submit(renderer, 8, callback(second)) == 0, "slot not reusable");
    check(!renderer.retire(7), "stale retirement");
    check(inspect(second, 8, device, 0) == texture, "missed texture reuse");
    check(renderer.retire(8), "second retirement");

    auto last = std::make_shared<Promise>();
    {
        BatchRenderer ephemeral(device);
        check(ObservedBatch(observed_fixture()).submit(ephemeral, 1, callback(last)) == 0,
              "independent slot rejected");
    }
    inspect(last, 1, device, 0xff0000ff);
    return 0;
}
}

int main() try {
    @autoreleasepool {
        return run();
    }
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
} catch (const ps5::gpu::Error& error) {
    std::cerr << error.reason << '\n';
    return 1;
}
