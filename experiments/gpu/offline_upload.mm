#include "offline_upload.hpp"
#import <Metal/Metal.h>
#include <sstream>

namespace ps5::gpu {
namespace {
// One guest wave per threadgroup. Do not assume a particular host SIMD width.
// Each lane reports its own store instead of racing on an untrusted address.
std::string emit_upload(const upload_detail::Plan& plan, size_t at) {
    using enum upload_detail::Instruction::Kind;
    if (plan.ops.size() > 256) throw Error{"upload_metal_instruction_limit", at};
    std::ostringstream out;
    out << R"(#include <metal_stdlib>
using namespace metal;
kernel void upload(device const uchar *src [[buffer(0)]], device const uint *args [[buffer(1)]],
                   device uint2 *stores [[buffer(2)]], uint3 group [[threadgroup_position_in_grid]],
                   uint lane [[thread_index_in_threadgroup]], uint3 grid [[threadgroups_per_grid]]) {
    uint slot = ((group.z * grid.y + group.y) * grid.x + group.x) * 64 + lane;
    uint s[108], v[16];
    s[16]=group.x; s[17]=group.y; s[18]=group.z;
    v[0]=lane%8; v[1]=lane/8;
    uint2 live = uint2(~0u);
    bool scc = false;
    uint halfIndex = lane/32, bit = 1u << (lane%32);
    bool activeLane = true;
    threadgroup uint votes[64];
    stores[slot] = uint2(~0u,0u);
)";
    auto reg = [](Word r) -> std::string {
        if (r >= 256) return "v[" + std::to_string(r-256) + "]";
        if (r >= 128) return std::to_string(r-128) + "u";
        return "s[" + std::to_string(r) + "]";
    };
    auto pair = [&](Word r) -> std::string {
        return r == 126 ? "live" : "uint2(" + reg(r) + "," + reg(r+1) + ")";
    };
    for (const auto& [kind, pc, d, x, y, z] : plan.ops) {
        auto save = [&](std::string value) {
            out << "{ uint2 t=" << value << "; " << reg(d) << "=t.x; " << reg(d+1) << "=t.y; ";
        };
        switch (kind) {
        case load:
            for (Word i=0; i<y; ++i) out << reg(d+i) << "=args[" << x/4+i << "];";
            break;
        case less: out << "scc=" << reg(x) << "<" << reg(y) << ";"; break;
        case select: save("scc ? live : uint2(0u)"); out << "}"; break;
        case bit_and: save(pair(x)+" & "+pair(y)); out << "scc=any(t!=0u);}"; break;
        case save_exec:
            out << "{ uint2 nextMask=live & " << pair(x) << ";";
            save("live");
            out << "live=nextMask; scc=any(live!=0u); activeLane=(live[halfIndex]&bit)!=0u;}}";
            break;
        case branch: out << "if (!any(live!=0u)) return;"; break;
        case scalar_mul: out << reg(d) << "=" << reg(x) << "*" << reg(y) << ";"; break;
        case greater:
            out << "votes[lane]=(activeLane && " << reg(x) << ">" << reg(y) << ") ? bit : 0u;"
                << "threadgroup_barrier(mem_flags::mem_threadgroup);"
                << "{uint2 tally=0u; for(uint i=0;i<32;++i) tally |= uint2(votes[i],votes[i+32]);";
            save("tally");
            out << "}} threadgroup_barrier(mem_flags::mem_threadgroup);";
            break;
        case shift_add: case multiply: case add_three: case add:
            out << "if(activeLane) " << reg(256+d) << "=(" << reg(x);
            if (kind == shift_add) out << " << (" << reg(y) << "&31u)";
            else out << (kind == multiply ? "*" : "+") << reg(y);
            out << ")";
            if (kind == add_three || kind == shift_add) out << "+" << reg(z);
            out << ";";
            break;
        case byte_load:
            out << "if(activeLane) " << reg(256+d) << "=" << reg(256+x) << "<" << plan.input.size()
                << "u ? src[" << reg(256+x) << "] : 0u;";
            break;
        case store:
            out << "if(activeLane) stores[slot]=uint2((v[" << x+2 << "]*" << plan.height
                << "u+v[" << x+1 << "])*" << plan.pitch << "u+v[" << x << "],"
                << "as_type<uint>(uchar4(v[" << y << "],v[" << y+1 << "],v[" << y+2
                << "],v[" << y+3 << "])));";
            break;
        }
        out << '\n';
    }
    return out.str()+"}";
}
}

Resource offline_upload_metal(const SubmissionCapture& capture, const CommandEvent& cmd) {
    const auto plan = upload_detail::prepare(capture, cmd);
    const auto source = emit_upload(plan, cmd.offset);
    // Prove all data-dependent accesses before submitting any work.
    const size_t count = size_t(plan.nx)*plan.ny*plan.nz*64;
    struct Store { Word pixel = ~0u, rgba = 0; };
    std::vector<Store> expected(count);
    std::vector<bool> written(plan.backing.size()/4);
    size_t base = 0;
    auto record = [&](Word lane, size_t pixel, Word rgba) {
        expected[base+lane] = {Word(pixel), rgba};
    };
    for (Word z=0; z<plan.nz; ++z)
        for (Word y=0; y<plan.ny; ++y)
            for (Word x=0; x<plan.nx; ++x, base+=64)
                upload_detail::execute(plan, record, written, x, y, z);

    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) throw Error{"metal_unavailable", cmd.offset};
        NSError* error = nil;
        auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:source.c_str()]
                                            options:nil error:&error];
        if (!library) {
            NSLog(@"%@", error);
            throw Error{"upload_metal_compile", cmd.offset};
        }
        auto pipeline = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"upload"]
                                                             error:&error];
        if (!pipeline || pipeline.maxTotalThreadsPerThreadgroup < 64)
            throw Error{"upload_metal_pipeline", cmd.offset};
        auto stores = [device newBufferWithLength:count*8 options:MTLResourceStorageModeShared];
        auto queue = [device newCommandQueue];
        auto commands = [queue commandBuffer];
        auto encoder = [commands computeCommandEncoder];
        if (!stores || !encoder) throw Error{"upload_metal_allocation", cmd.offset};
        [encoder setComputePipelineState:pipeline];
        auto bind = [&](upload_detail::Bytes bytes, NSUInteger slot) {
            auto buffer = [device newBufferWithBytes:bytes.data() length:bytes.size()
                                              options:MTLResourceStorageModeShared];
            if (!buffer) throw Error{"upload_metal_allocation", cmd.offset};
            [encoder setBuffer:buffer offset:0 atIndex:slot];
        };
        bind(plan.input, 0);
        bind(plan.constants, 1);
        [encoder setBuffer:stores offset:0 atIndex:2];
        [encoder dispatchThreadgroups:MTLSizeMake(plan.nx,plan.ny,plan.nz)
                threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.status != MTLCommandBufferStatusCompleted)
            throw Error{"upload_metal_execution", cmd.offset};
        const auto* words = static_cast<const Word*>(stores.contents);
        Resource result{plan.target, {plan.backing.begin(), plan.backing.end()}};
        for (size_t i=0; i<count; ++i) {
            const Word pixel = words[2*i];
            if (pixel != expected[i].pixel || words[2*i+1] != expected[i].rgba)
                throw Error{"upload_metal_mismatch", cmd.offset};
            if (pixel != ~0u)
                std::memcpy(result.bytes.data()+4*pixel, words+2*i+1, 4);
        }
        return result;
    }
}
}
