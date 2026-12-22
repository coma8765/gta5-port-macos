#include "realtime_pipeline_archive.hpp"
#include <iostream>
#include <stdexcept>

using namespace ps5::gpu::realtime_detail;

namespace {
void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void test_ownership() {
    auto bytes = std::make_shared<const std::vector<uint8_t>>(256, 19);
    auto expected = bytes->data();
    auto data = retained_library_data(bytes);
    bytes.reset();
    const void* mapping = nullptr;
    size_t count = 0;
    auto retained = dispatch_data_create_map(data, &mapping, &count);
    check(retained && count == 256 && mapping == expected && static_cast<const uint8_t*>(mapping)[255] == 19,
          "library data copied or invalidated");
}

void test_archive(id<MTLDevice> device, const char* file) {
    auto source = @"#include <metal_stdlib>\n"
                   "using namespace metal;\n"
                   "vertex float4 v(uint i [[vertex_id]]) { return float4(i, 0, 0, 1); }\n"
                   "fragment float4 f() { return float4(1); }\n"
                   "fragment float4 g() { return float4(0); }";
    NSError* error = nil;
    auto lib = [device newLibraryWithSource:source options:nil error:&error];
    check(lib != nil, "test library");
    auto desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = [lib newFunctionWithName:@"v"];
    desc.fragmentFunction = [lib newFunctionWithName:@"f"];
    desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    {
        PipelineArchive archive;
        archive.configure(device, file, file);
        check(!archive.loaded() && archive.create(device, desc, &error), "missing archive fallback");
    }
    {
        PipelineArchive archive;
        archive.configure(device, file, nullptr);
        check(archive.loaded(), "recorded archive not loaded");
        check(archive.create(device, desc, &error) && archive.hits == 1, "matching pipeline miss");
        desc.fragmentFunction = [lib newFunctionWithName:@"g"];
        check(archive.create(device, desc, &error) && archive.hits == 1, "different fragment fallback");
        check(!desc.binaryArchives.count, "mutated input descriptor");
    }
    // Never replace an existing capture destination.
    auto path = [NSString stringWithUTF8String:file];
    auto bytes = [NSData dataWithContentsOfFile:path];
    {
        PipelineArchive archive;
        archive.configure(device, nullptr, file);
        check(archive.create(device, desc, &error) != nil, "existing output fallback");
    }
    check([bytes isEqualToData:[NSData dataWithContentsOfFile:path]], "overwrote existing file");
}
}

int main() {
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        auto path = [NSTemporaryDirectory() stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
        int result = 0;
        try {
            test_ownership();
            test_archive(device, path.fileSystemRepresentation);
        } catch (const std::exception& e) {
            std::cerr << e.what() << '\n';
            result = 1;
        }
        unlink(path.fileSystemRepresentation);
        return result;
    }
}
