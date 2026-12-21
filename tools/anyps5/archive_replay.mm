#import <Metal/Metal.h>
#include "archive_replay.hpp"
#include "archive_vertex.hpp"
#include "archive_pixel.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include "gpu/submission.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>

namespace archive_graphics {
using namespace ps5::gpu;
using ShaderRecompiler::RdnaInstructionDecoder;
namespace fs = std::filesystem;
namespace {
template<class T>
std::vector<T> load(const fs::path& path, size_t limit) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const std::streamoff length = file.tellg();
    if (length <= 0 || size_t(length) > limit || length % sizeof(T))
        throw std::runtime_error("invalid file extent");
    std::vector<T> data(length / sizeof(T));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(data.data()), length))
        throw std::runtime_error("short input");
    return data;
}

id<MTLFunction> compile(id<MTLDevice> device, const std::string& source, NSString* name) {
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
    if (!library) throw std::runtime_error(error.localizedDescription.UTF8String);
    auto function = [library newFunctionWithName:name];
    if (!function) throw std::runtime_error("missing Metal entry point");
    return function;
}

void entry(const CommandEvent& draw, Word reg, const WordBuffer& code) {
    const auto lo = draw.require(reg), hi = draw.require(reg + 1);
    if (hi > 255 || !code.address || code.words.empty() ||
        ((Address(hi) << 40) | (Address(lo) << 8)) != code.address ||
        code.words.size() > ((Address{1} << 48) - code.address) / 4)
        throw Error{"invalid_graphics_entry", draw.offset, code.address};
}
}

// Fixed diagnostic raster state. The caller owns the stage snapshots and
// qualifies the nonlegacy passthrough ABI, full EXEC and float export modes.
Pixels probe_draw(const CommandEvent& draw, const WordBuffer& vertex,
                  const WordBuffer& fragment, std::span<const Snapshot> memory) {
    if (!draw.is_reduced_draw() || draw.count != 3 || draw.first_vertex() ||
        draw.require(0xc242) != Word(PrimitiveTopology::triangle_list))
        throw Error{"unsupported_graphics_range", draw.offset};
    entry(draw, 0x2cc8, vertex);
    entry(draw, 0x2c08, fragment);
    const auto mode = draw.require(0xa1c5);
    auto vs = vertex_msl(RdnaInstructionDecoder{}.Decode(vertex.words));
    auto ps = pixel_msl(RdnaInstructionDecoder{}.Decode(fragment.words), mode);
    auto bindings = [&](Word base, std::span<const Read> reads) {
        std::vector<Word> user;
        for (Word i = 0; i < 32; ++i) {
            auto value = draw.get(base + i);
            if (!value) break;
            user.push_back(*value);
        }
        return archive_graphics::bind(reads, user, memory);
    };
    const auto vertex_buffers = bindings(0x2c8c, vs.reads);
    const auto pixel_buffers = bindings(0x2c0c, ps.reads);
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) throw Error{"metal_unavailable", draw.offset};
        auto desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = compile(device, vs.source, @"archive_vertex");
        desc.fragmentFunction = compile(device, ps.source, @"archive_pixel");
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
        NSError* error = nil;
        auto pipeline = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!pipeline) throw std::runtime_error(error.localizedDescription.UTF8String);
        auto td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                        width:side height:side mipmapped:NO];
        td.storageMode = MTLStorageModeShared;
        td.usage = MTLTextureUsageRenderTarget;
        auto target = [device newTextureWithDescriptor:td];
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0,0,0,0);
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto queue = [device newCommandQueue];
        auto commands = [queue commandBuffer];
        if (!target || !commands) throw Error{"graphics_allocation", draw.offset};
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        if (!encoder) throw Error{"graphics_encoder", draw.offset};
        [encoder setRenderPipelineState:pipeline];
        for (const auto& [slot, bytes] : vertex_buffers) {
            auto buffer = [device newBufferWithBytes:bytes.data() length:bytes.size()
                                              options:MTLResourceStorageModeShared];
            if (!buffer) throw Error{"graphics_buffer", draw.offset};
            [encoder setVertexBuffer:buffer offset:0 atIndex:slot];
        }
        for (const auto& [slot, bytes] : pixel_buffers) {
            // Small read-only bindings fit in the command itself. No staging
            // blit or private copy of the full guest descriptor allocation.
            if (bytes.size() <= 4096) {
                [encoder setFragmentBytes:bytes.data() length:bytes.size() atIndex:slot];
            } else {
                auto buffer = [device newBufferWithBytes:bytes.data() length:bytes.size()
                                                  options:MTLResourceStorageModeShared];
                if (!buffer) throw Error{"graphics_buffer", draw.offset};
                [encoder setFragmentBuffer:buffer offset:0 atIndex:slot];
            }
        }
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:draw.count];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.status != MTLCommandBufferStatusCompleted)
            throw Error{"graphics_execution", draw.offset};
        Pixels pixels;
        [target getBytes:pixels.data() bytesPerRow:side*4*sizeof(float)
              fromRegion:MTLRegionMake2D(0,0,side,side) mipmapLevel:0];
        return pixels;
    }
}

int replay(const char* path) try {
    auto capture = decode_submission(load<uint8_t>(path, max_submission_bytes));
    validate_submission(capture);
    if (capture.origin != Origin::generated) throw Error{"generated_only", 8};
    std::vector<Snapshot> memory;
    for (const auto& r : capture.resources) memory.push_back({r.address, r.bytes});
    CommandReducer reducer([](Word r) {
        return r == 0x2cc8 || r == 0x2cc9 || r == 0x2c08 || r == 0x2c09 ||
               (r >= 0x2c0c && r < 0x2c2c) || (r >= 0x2c8c && r < 0x2cac) ||
               r == 0xc242 || r == 0xa1c5;
    });
    auto draws = reducer.reduce({capture.commands.words, memory});
    if (draws.size() != 1 || draws.front().offset + 3 != capture.commands.words.size())
        throw Error{"expected_single_draw", 0};
    const auto pixels = probe_draw(draws.front(), capture.vertex, capture.fragment, memory);
    return std::cout.write(reinterpret_cast<const char*>(pixels.data()), sizeof(pixels)) ? 0 : 1;
} catch (const Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return std::string_view(e.reason) == "metal_unavailable" ? 77 : 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}

// Check each extracted allocation independently. A rejected instruction is
// inventory data. A broken Metal translation must fail the entire check.
int scan(const char* directory) try {
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        std::vector<fs::path> files;
        for (const auto& file : fs::directory_iterator(directory)) {
            const auto path = file.path();
            if (!file.is_regular_file() || path.extension() != ".bin") continue;
            auto name = path.stem().string();
            if (!name.starts_with("pixel-") && !name.starts_with("primitive-")) continue;
            auto id = name.substr(name.find('-')+1);
            if (id.empty() || id.find_first_not_of("0123456789") != std::string::npos)
                throw std::runtime_error("invalid archive identifier");
            files.push_back(path);
        }
        if (files.empty()) throw std::runtime_error("no archive inputs");
        std::sort(files.begin(), files.end());
        std::cout << "file,status,export_mode,scalar_reads,detail\n";
        for (const auto& path : files) @autoreleasepool {
            auto code = load<Word>(path, 524288);
            auto name = path.filename().string();
            const bool pixel = name.starts_with("pixel-");
            unsigned mode = 0;
            MetalStage stage;
            try {
                auto program = RdnaInstructionDecoder{}.Decode(code);
                if (pixel) {
                    // Explicit diagnostic assumptions, never a draw binding.
                    for (const auto& i : program.instructions)
                        if (i.op == ShaderRecompiler::RdnaOpcode::Exp)
                            mode = i.exportIsCompressed ? 4 : 9;
                    stage = pixel_msl(program, mode);
                } else {
                    stage = vertex_msl(program);
                }
            } catch (const std::exception& e) {
                std::string message = e.what();
                for (char& c : message) if (c == ',' || c == '\n' || c == '\r') c = ' ';
                std::cout << name << ",unsupported,,, " << message << '\n';
                continue;
            }
            compile(device, stage.source, pixel ? @"archive_pixel" : @"archive_vertex");
            std::cout << name << ",compiled," << mode << ',' << stage.reads.size() << ",\n";
        }
        return std::cout ? 0 : 1;
    }
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
}
