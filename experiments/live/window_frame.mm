#import <Metal/Metal.h>
#include "window_frame.hpp"
#include <stdexcept>

namespace ps5::runtime::live_profile {
DisplayFrame make_window_frame(uint32_t width, uint32_t height, std::span<const uint8_t> rgba) {
    if (!width || !height || width > 16384 || height > 16384 || rgba.size() != size_t(width) * height * 4)
        throw std::runtime_error("invalid_window_frame");
    @autoreleasepool {
        static id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        auto buffer = [device newBufferWithBytes:rgba.data() length:rgba.size()
                                        options:MTLResourceStorageModeShared];
        if (!buffer) throw std::runtime_error("window_frame_allocation_failed");
        return {std::shared_ptr<const void>((__bridge_retained const void*)buffer, CFRelease),
                0, width, height};
    }
}
}
