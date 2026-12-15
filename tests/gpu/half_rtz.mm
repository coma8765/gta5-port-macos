#import <Metal/Metal.h>
#include "gpu/shader/half_rtz.hpp"

#include <bit>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <vector>

namespace {
// Construct the nonnegative binary16 values as exact binary32 multiples
// of their binade spacing. This oracle never rounds a float to half.
float boundary(int code) {
    const auto exponent = code / 1024;
    const auto fraction = code % 1024;
    return exponent == 0 ? std::ldexp(float(fraction), -24)
                         : std::ldexp(float(1024 + fraction), exponent - 25);
}

struct Cases {
    std::vector<uint32_t> input, expected;

    void add(float value, float truncated) {
        input.push_back(std::bit_cast<uint32_t>(value));
        expected.push_back(std::bit_cast<uint32_t>(truncated));
    }

    Cases() {
        add(-0.0f, -0.0f);
        for (int code = 0; code < 0x3c00; ++code) {
            const float lo = boundary(code), hi = boundary(code + 1);
            add(lo, lo);
            add(std::nextafter(lo, hi), lo);
            add((lo + hi) * 0.5f, lo);
            // Nearest rounding would select hi for the last two probes.
            add(lo + (hi - lo) * 0.75f, lo);
            add(std::nextafter(hi, lo), lo);
        }
        add(1.0f, 1.0f);
    }
};

int fail(const char* stage, NSError* error = nil) {
    std::cerr << stage << (error ? error.localizedDescription.UTF8String : "") << '\n';
    return 1;
}
}

int main() {
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        const auto source = "#include <metal_stdlib>\nusing namespace metal;\n" +
                            ps5::gpu::emit_half_rtz() + R"(
kernel void probe(device const uint* in_bits [[buffer(0)]],
                  device uint* out_bits [[buffer(1)]],
                  uint i [[thread_position_in_grid]]) {
    out_bits[i] = as_type<uint>(guest_half_rtz(as_type<float>(in_bits[i])));
}
)";
        auto options = [MTLCompileOptions new];
        if (@available(macOS 15, *)) options.mathMode = MTLMathModeSafe;
#if __MAC_OS_X_VERSION_MIN_REQUIRED < 150000
        else options.fastMathEnabled = NO;
#endif
        NSError* error = nil;
        auto lib = [device newLibraryWithSource:[NSString stringWithUTF8String:source.c_str()]
                                       options:options error:&error];
        if (!lib) return fail("compile ", error);
        auto function = [lib newFunctionWithName:@"probe"];
        if (!function) return fail("missing probe");
        auto pipeline = [device newComputePipelineStateWithFunction:function error:&error];
        if (!pipeline) return fail("pipeline ", error);

        const Cases cases;
        const auto count = cases.input.size(), bytes = count * sizeof(uint32_t);
        auto input = [device newBufferWithBytes:cases.input.data() length:bytes
                                       options:MTLResourceStorageModeShared];
        __attribute__((objc_precise_lifetime)) id<MTLBuffer> output =
            [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
        if (!input || !output) return fail("buffers");
        auto queue = [device newCommandQueue];
        auto commands = [queue commandBuffer];
        auto encoder = [commands computeCommandEncoder];
        if (!encoder) return fail("encoder");
        [encoder setComputePipelineState:pipeline];
        [encoder setBuffer:input offset:0 atIndex:0];
        [encoder setBuffer:output offset:0 atIndex:1];
        [encoder dispatchThreads:MTLSizeMake(count, 1, 1)
           threadsPerThreadgroup:MTLSizeMake(pipeline.threadExecutionWidth, 1, 1)];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.status != MTLCommandBufferStatusCompleted)
            return fail("execution ", commands.error);

        const auto* actual = static_cast<const uint32_t*>(output.contents);
        for (size_t i = 0; i < count; ++i) {
            if (actual[i] != cases.expected[i]) {
                std::cerr << std::hex << "input=" << cases.input[i] << " expected="
                          << cases.expected[i] << " got=" << actual[i] << '\n';
                return 1;
            }
        }
        return 0;
    }
}
