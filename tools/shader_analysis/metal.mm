// Compile and look up a function like tools/anyps5/archive_replay.mm. No draw or dispatch.
#import <Metal/Metal.h>
#include <stdexcept>
#include <string>

bool compile_metal(const std::string& source, bool pixel) {
    @autoreleasepool {
        static id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) return false;
        auto options = [MTLCompileOptions new];
        if (@available(macOS 15.0, *)) options.mathMode = MTLMathModeSafe;
        else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            options.fastMathEnabled = NO;
#pragma clang diagnostic pop
        }
        NSError* error = nil;
        auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:source.c_str()]
                                           options:options error:&error];
        if (!library)
            throw std::runtime_error(error.localizedDescription.UTF8String ?: "Metal compilation failed");
        auto entry = [library newFunctionWithName:(pixel ? @"archive_pixel" : @"archive_vertex")];
        if (!entry) throw std::runtime_error("missing Metal entry point");
        return true;
    }
}
