#import <Foundation/Foundation.h>
#include "vulkan.hpp"
#include "workload.hpp"

#include <algorithm>
#include <chrono>
#include <iostream>
#include <string_view>
#include <sys/resource.h>

namespace {
using Clock = std::chrono::steady_clock;
double ms(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

// Use the very same decoded objects on both routes. Repeat after the texture
// rebind to catch stale contents and incorrect pipeline reuse.
int verify() {
    MetalRenderer metal;
    VulkanRenderer vulkan;
    for (unsigned i = 0; i < 8; ++i) {
        const auto test = workload(i);
        Readback mc{}, mf{}, vc{}, vf{};
        if (int rc = metal.render(test.draw, test.shaders, mc, mf)) return rc;
        if (int rc = vulkan.render(test.draw, test.shaders, vc, vf)) return rc;
        if (test.draw.fence != i + 1 || !validate(test, mc, mf) || !validate(test, vc, vf) ||
            mc != vc || !equivalent(mf, vf)) {
            std::cerr << "comparison_failed fence=" << test.draw.fence << '\n';
            return 1;
        }
    }
    if (metal.device_name() != vulkan.device_name()) {
        std::cerr << "different_devices " << metal.device_name() << " / " << vulkan.device_name() << '\n';
        return 1;
    }
    std::cout << "verified 8 draws per backend on " << metal.device_name() << '\n';
    return 0;
}

// Run one backend per process so peak resident memory and first-use costs
// do not include the other renderer's device, queue or pipeline allocations.
template<class Renderer>
int measure(NSString *name) {
    constexpr unsigned warmup = 20, count = 1000;
    std::array<double, count> times;
    double first = 0, compile = 0;
    Readback clear{}, frame{};
    auto cold = Clock::now();
    Renderer renderer;
    const double setup = ms(cold);
    for (unsigned i = 0; i < warmup + count; ++i) {
        const auto test = workload(i);
        auto start = Clock::now();
        @autoreleasepool {
            if (int rc = renderer.render(test.draw, test.shaders, clear, frame)) return rc;
        }
        double elapsed = ms(start);
        if (!i) {
            first = setup + elapsed;
            compile = renderer.compile_ms();
        }
        if (test.draw.fence != i + 1 || !validate(test, clear, frame)) {
            std::cerr << "validation_failed fence=" << test.draw.fence << '\n';
            return 1;
        }
        if (i >= warmup) times[i - warmup] = elapsed;
    }
    std::sort(times.begin(), times.end());
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage)) return 1;
    NSDictionary *report = @{
        @"backend": name, @"device": @(renderer.device_name().c_str()),
        @"first_render_ms": @(first), @"first_pipeline_ms": @(compile),
        @"warmup": @(warmup), @"draws": @(count), @"last_fence": @(count + warmup),
        @"p50_ms": @(times[count / 2 - 1]), @"p95_ms": @(times[count * 95 / 100 - 1]),
        @"peak_rss_bytes": @(usage.ru_maxrss)
    };
    NSData *json = [NSJSONSerialization dataWithJSONObject:report options:0 error:nil];
    if (!json) return 1;
    std::cout.write(static_cast<const char*>(json.bytes), json.length) << '\n';
    return 0;
}
}

int main(int argc, char** argv) try {
    @autoreleasepool {
        std::string_view mode = argc == 2 ? argv[1] : "";
        if (mode == "--verify") return verify();
        if (mode == "--metal") return measure<MetalRenderer>(@"metal");
        if (mode == "--moltenvk") return measure<VulkanRenderer>(@"moltenvk");
        std::cerr << "usage: gpu_compare --verify|--metal|--moltenvk\n";
        return 2;
    }
} catch (const ps5::gpu::Error& error) {
    std::cerr << error.reason << " offset=" << error.offset << '\n';
    return 1;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
