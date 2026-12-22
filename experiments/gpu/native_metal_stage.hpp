#pragma once

#include "realtime_pipeline_archive.hpp"

namespace ps5::gpu::native_metal {

// A verified metallib and a freshly translated archive module have distinct
// binding contracts. Both must resolve the requested stage on this device.
inline id<MTLFunction> resolve(id<MTLDevice> device, id<MTLLibrary> library,
                               NSString* entry, MTLFunctionType type) {
    if (!device || library.device != device || !entry.length) return nil;
    auto function = [library newFunctionWithName:entry];
    if (function.device != device || function.functionType != type) return nil;
    return function;
}

// The owner supplies its validated vertex layout, attachments and blend
// state. Check cached functions as well as newly resolved ones before any
// archive lookup. A rejected descriptor must never populate an archive.
inline id<MTLRenderPipelineState> pipeline(id<MTLDevice> device, MTLRenderPipelineDescriptor* desc,
                                           realtime_detail::PipelineArchive* archive, NSError** error) {
    if (!device || desc.vertexFunction.device != device || desc.fragmentFunction.device != device ||
        desc.vertexFunction.functionType != MTLFunctionTypeVertex ||
        desc.fragmentFunction.functionType != MTLFunctionTypeFragment)
        return nil;
    return archive ? archive->create(device, desc, error)
                   : [device newRenderPipelineStateWithDescriptor:desc error:error];
}

}
