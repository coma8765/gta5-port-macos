#pragma once

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <cstdint>
#include <cstdio>
#include <memory>
#include <unistd.h>
#include <vector>

namespace ps5::gpu::realtime_detail {

// dispatch_data_create normally copies. The immutable owner stays alive
// until Metal releases its last reference, including after cache eviction.
using LibraryBytes = std::shared_ptr<const std::vector<uint8_t>>;
inline dispatch_data_t retained_library_data(LibraryBytes bytes) {
    return dispatch_data_create(bytes->data(), bytes->size(), nullptr, ^{ (void)bytes; });
}

// The driver matches the full validated descriptor. Persisting a binary
// archive never authorizes a guest binding or bypasses library validation.
// One owner per persistent replay, called only by its render thread.
class PipelineArchive {
    id<MTLBinaryArchive> input = nil;
    id<MTLBinaryArchive> recording = nil;
    NSString* destination = nil;
    bool populated = false;
    bool report = false;
    size_t requests{};

    static NSString* absolute_path(const char* path) {
        return path && *path == '/' ? [NSString stringWithUTF8String:path] : nil;
    }

    // Write once at teardown of an explicit capture session. Publish with
    // link(2) so an existing file is never replaced, even by another writer.
    void publish() const {
        if (!populated) return;
        auto temporary = [destination stringByAppendingFormat:@".%@", NSUUID.UUID.UUIDString];
        auto url = [NSURL fileURLWithPath:temporary];
        if ([recording serializeToURL:url error:nullptr]) {
            link(temporary.fileSystemRepresentation, destination.fileSystemRepresentation);
        }
        unlink(temporary.fileSystemRepresentation);
    }

public:
    PipelineArchive() = default;
    PipelineArchive(const PipelineArchive&) = delete;
    PipelineArchive& operator=(const PipelineArchive&) = delete;
    ~PipelineArchive() {
        if (populated) @autoreleasepool { publish(); }
        if (report)
            std::fprintf(stderr, "RT_PIPELINES archive_loaded=%d requests=%zu archive_hits=%zu\n",
                         loaded(), requests, hits);
    }

    void configure(id<MTLDevice> device, const char* read_path, const char* capture_path) {
        report = read_path || capture_path;
        if (auto path = absolute_path(read_path); path && [NSFileManager.defaultManager fileExistsAtPath:path]) {
            auto desc = [MTLBinaryArchiveDescriptor new];
            desc.url = [NSURL fileURLWithPath:path];
            input = [device newBinaryArchiveWithDescriptor:desc error:nullptr];
        }
        destination = absolute_path(capture_path);
        if (destination && ![NSFileManager.defaultManager fileExistsAtPath:destination])
            recording = [device newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new] error:nullptr];
    }

    bool loaded() const { return input != nil; }
    size_t hits{};

    id<MTLRenderPipelineState> create(id<MTLDevice> device, MTLRenderPipelineDescriptor* desc, NSError** error) {
        ++requests;
        id<MTLRenderPipelineState> state = nil;
        if (input) {
            MTLRenderPipelineDescriptor* lookup = [desc copy];
            lookup.binaryArchives = @[input];
            state = [device newRenderPipelineStateWithDescriptor:lookup
                options:MTLPipelineOptionFailOnBinaryArchiveMiss reflection:nullptr error:nullptr];
            if (state) ++hits;
        }
        // Retry with the original descriptor on absent, incompatible or
        // incomplete archives. Only the normal pipeline error is terminal.
        if (!state) state = [device newRenderPipelineStateWithDescriptor:desc error:error];
        if (state && recording && [recording addRenderPipelineFunctionsWithDescriptor:desc error:nullptr])
            populated = true;
        return state;
    }
};

}
