// Build against the platform library alone. Keep the experiments include
// path out of this target so accidental reverse dependencies fail the build.
#include "gpu/metal/observed_batch.hpp"
#include "observed_fixture.hpp"

#include <chrono>
#include <future>
#include <iostream>
#include <stdexcept>

namespace {
struct Frame {
    uint64_t token;
    id<MTLTexture> texture;
    NSError* error;
};

void check(bool value, const char* why) {
    if (!value) throw std::runtime_error(why);
}

// Verification only. Production callers pass the completed texture on to
// the consumer and retire it only after that consumer releases the frame.
void compare(id<MTLTexture> texture, const std::vector<uint8_t>& reference) {
    const auto pitch = texture.width * 4;
    check(reference.size() == pitch * texture.height, "size mismatch");
    std::vector<uint8_t> actual(reference.size());
    [texture getBytes:actual.data() bytesPerRow:pitch
          fromRegion:MTLRegionMake2D(0, 0, texture.width, texture.height)
         mipmapLevel:0];
    check(actual == reference, "offscreen and native output differ");
}

int run() {
    auto device = MTLCreateSystemDefaultDevice();
    if (!device) return 77;
    BatchRenderer renderer(device);
    uint64_t sequence = 0;
    for (bool unbound : {false, true, false}) {
        const ObservedBatch batch(observed_fixture(unbound));
        std::vector<uint8_t> reference;
        check(batch.run(renderer, reference) == 0, "offscreen execution failed");
        const auto translations = renderer.translations();
        const auto pipelines = renderer.pipelines();
        const auto allocations = renderer.allocations();

        auto promise = std::make_shared<std::promise<Frame>>();
        auto future = promise->get_future();
        auto callback = ^(uint64_t token, id<MTLTexture> texture, double, NSError* error) {
            promise->set_value({token, texture, error});
        };
        check(batch.submit(renderer, ++sequence, callback) == 0, "native execution failed");
        check(future.wait_for(std::chrono::seconds(10)) == std::future_status::ready,
              "native completion missing");
        const auto frame = future.get();
        check(!frame.error && frame.token == sequence && frame.texture.device == device,
              "invalid handoff");
        check(frame.texture.pixelFormat == MTLPixelFormatRGBA8Unorm, "unexpected format");
        compare(frame.texture, reference);
        check(renderer.retire(sequence), "retirement failed");
        check(renderer.translations() == translations && renderer.pipelines() == pipelines &&
              renderer.allocations() == allocations, "native path missed warm resources");
    }
    return 0;
}
}

int main() try {
    @autoreleasepool { return run(); }
} catch (const ps5::gpu::Error& e) {
    std::cerr << e.reason << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
