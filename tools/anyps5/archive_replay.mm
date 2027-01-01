#import <Metal/Metal.h>
#include "archive_replay.hpp"
#include "archive_vertex.hpp"
#include "archive_pixel.hpp"
#include "archive_sample_view.hpp"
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

static std::vector<Word> user_words(const CommandEvent& draw, Word base) {
    std::vector<Word> user;
    for (Word i = 0; i < 32; ++i) {
        auto value = draw.get(base + i);
        if (!value) break;
        user.push_back(*value);
    }
    return user;
}

static Pixels render_bound_draw(const CommandEvent& draw, const WordBuffer& fragment,
        std::span<const Snapshot> memory, PixelWriteback* writeback, std::span<const Word> vertex_user,
        const MetalStage& vs, std::span<const Bound> vertex_buffers) {
    auto get = [&](unsigned reg){ return draw.get(reg); };
    auto request = pixel_request(get,vs.varyings,true);
    request.resources(get,memory);
    request.base = fragment.address;
    auto ps = pixel_msl(RdnaInstructionDecoder{}.Decode(fragment.words),request,writeback);
    // This diagnostic owns one RGBA32Float texture. Never bind an integer
    // output, a second attachment or a different recorded destination to it.
    if (ps.formats > 9 || *request.shader_mask > 15 || !request.color_info[0] ||
        ((*request.color_info[0] >> 2) & 31) != 14 || ((*request.color_info[0] >> 8) & 7) != 7)
        throw Error{"unsupported_pixel_destination",draw.offset};
    const auto pixel_user = ps.specialized() ? request.users : user_words(draw,0x2c0c);
    std::span<const Word> prefix;
    if (ps.m0 != 128 || ps.user_words)
        prefix = pixel_user_prefix(ps, draw.require(0x2c0b), pixel_user, draw.offset);
    const auto pixel_buffers = archive_graphics::bind(ps.reads, pixel_user, memory);
    auto indexed = [&](const MetalStage& stage, const auto& buffers, const auto& users,
                       unsigned vertex_count = 0) {
        std::vector<BufferView> views;
        for (const auto& request : stage.buffers) {
            auto words = descriptor<4>(request.descriptor, stage.reads, buffers, users);
            views.push_back(indexed_view(request, words, memory, stage.reads, buffers, users, vertex_count));
        }
        return views;
    };
    const auto vertex_indexed = indexed(vs, vertex_buffers, vertex_user, draw.count);
    const auto pixel_indexed = indexed(ps, pixel_buffers, pixel_user);
    std::vector<SampleView> vertex_images;
    for (const auto& sample : vs.samples)
        vertex_images.push_back(resolve_sample(sample,vs.reads,vertex_buffers,vertex_user,memory));
    std::vector<SampleView> images;
    for (const auto& sample : ps.samples)
        images.push_back(resolve_sample(sample, ps.reads, pixel_buffers, pixel_user, memory));
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) throw Error{"metal_unavailable", draw.offset};
        auto desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = compile(device, vs.source, @"archive_vertex");
        desc.fragmentFunction = compile(device, ps.source, @"archive_pixel");
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
        const MTLColorWriteMask channels[]{MTLColorWriteMaskRed, MTLColorWriteMaskGreen,
                                           MTLColorWriteMaskBlue, MTLColorWriteMaskAlpha};
        MTLColorWriteMask writes = MTLColorWriteMaskNone;
        for (unsigned lane = 0; lane < 4; ++lane)
            if (ps.write_mask & (1u << lane)) writes |= channels[lane];
        desc.colorAttachments[0].writeMask = writes;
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
        if (!prefix.empty())
            [encoder setFragmentBytes:prefix.data() length:prefix.size_bytes() atIndex:ps.user_slot];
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
        auto bind_indexed = [&](const MetalStage& stage, const auto& views, bool vertex_stage) {
            if (views.empty()) return;
            const auto words = indexed_shapes(views);
            const auto slot = stage.buffers.front().shape_slot;
            const auto length = words.size() * sizeof(words[0]);
            if (vertex_stage) [encoder setVertexBytes:words.data() length:length atIndex:slot];
            else [encoder setFragmentBytes:words.data() length:length atIndex:slot];
            for (size_t n = 0; n < views.size(); ++n) {
                const auto& b = stage.buffers[n];
                const auto& view = views[n];
                auto buffer = [device newBufferWithBytes:view.bytes.data() length:view.bytes.size()
                                                  options:MTLResourceStorageModeShared];
                if (!buffer) throw Error{"graphics_buffer", draw.offset};
                if (vertex_stage) {
                    [encoder setVertexBuffer:buffer offset:0 atIndex:b.slot];
                } else {
                    [encoder setFragmentBuffer:buffer offset:0 atIndex:b.slot];
                }
            }
        };
        bind_indexed(vs,vertex_indexed,true);
        bind_indexed(ps,pixel_indexed,false);
        auto upload = [&](const SampleView& sample, bool volume) {
            const auto& view = sample.image;
            auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                        width:view.width height:view.height mipmapped:NO];
            if (volume) {
                desc.textureType = MTLTextureType3D;
                desc.depth = sample.depth;
            }
            desc.storageMode = MTLStorageModeShared;
            desc.usage = MTLTextureUsageShaderRead;
            auto texture = [device newTextureWithDescriptor:desc];
            if (!texture) throw Error{"graphics_texture", draw.offset};
            if (volume) {
                [texture replaceRegion:MTLRegionMake3D(0,0,0,view.width,view.height,sample.depth)
                           mipmapLevel:0 slice:0 withBytes:view.bytes.data()
                           bytesPerRow:view.row_bytes bytesPerImage:sample.slice_bytes()];
            } else {
                [texture replaceRegion:MTLRegionMake2D(0,0,view.width,view.height) mipmapLevel:0
                             withBytes:view.bytes.data() bytesPerRow:view.row_bytes];
            }
            return texture;
        };
        auto sampler_for = [&](bool volume) {
            auto state = [MTLSamplerDescriptor new];
            state.normalizedCoordinates = YES;
            state.minFilter = state.magFilter = MTLSamplerMinMagFilterNearest;
            state.sAddressMode = state.tAddressMode = MTLSamplerAddressModeClampToEdge;
            if (volume) state.rAddressMode = MTLSamplerAddressModeClampToEdge;
            auto sampler = [device newSamplerStateWithDescriptor:state];
            if (!sampler) throw Error{"graphics_texture", draw.offset};
            return sampler;
        };
        for (size_t slot = 0; slot < vertex_images.size(); ++slot) {
            const auto& s = vs.samples[slot];
            [encoder setVertexTexture:upload(vertex_images[slot], s.volume) atIndex:slot];
            if (!s.load) [encoder setVertexSamplerState:sampler_for(s.volume) atIndex:slot];
        }
        for (size_t slot = 0; slot < images.size(); ++slot) {
            const auto& s = ps.samples[slot];
            [encoder setFragmentTexture:upload(images[slot], s.volume) atIndex:slot];
            if (!s.load) [encoder setFragmentSamplerState:sampler_for(s.volume) atIndex:slot];
        }
        id<MTLBuffer> output = nil;
        id<MTLTexture> image = nil;
        // One triangle, one sample, one scissored pixel and no helpers
        // issuing stores gives at most one non-atomic writer.
        if (writeback && writeback->kind != OutputKind::counter)
            [encoder setScissorRect:MTLScissorRect{0,side-1,1,1}];
        const Word zero = 0;
        if (writeback && writeback->kind == OutputKind::image) {
            auto storage = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                         width:1 height:1 mipmapped:NO];
            storage.storageMode = MTLStorageModeShared;
            storage.usage = MTLTextureUsageShaderWrite;
            image = [device newTextureWithDescriptor:storage];
            if (!image) throw Error{"image_allocation",draw.offset};
            [image replaceRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:0 withBytes:&zero bytesPerRow:4];
            [encoder setFragmentTexture:image atIndex:0];
        } else if (writeback) {
            output = [device newBufferWithBytes:&zero length:sizeof(zero) options:MTLResourceStorageModeShared];
            if (!output) throw Error{"output_allocation",draw.offset};
            [encoder setFragmentBuffer:output offset:0 atIndex:0];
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
        if (image) [image getBytes:&writeback->value bytesPerRow:4
                         fromRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:0];
        else if (output) std::memcpy(&writeback->value,output.contents,sizeof(writeback->value));
        return pixels;
    }
}

// Fixed diagnostic raster state. The caller owns the stage snapshots and
// qualifies the nonlegacy passthrough ABI, full EXEC and float export modes.
static Pixels render_draw(const CommandEvent& draw, const WordBuffer& vertex,
                  const WordBuffer& fragment, std::span<const Snapshot> memory, PixelWriteback* writeback) {
    if (!draw.is_reduced_draw() || draw.count != 3 || draw.first_vertex() ||
        draw.require(0xc242) != Word(PrimitiveTopology::triangle_list))
        throw Error{"unsupported_graphics_range", draw.offset};
    entry(draw, 0x2cc8, vertex);
    entry(draw, 0x2c08, fragment);
    const auto vertex_user = user_words(draw,0x2c8c);
    const VertexState state{.base=vertex.address,.users=vertex_user,.memory=memory,.vertex_count=draw.count};
    Pixels pixels;
    state.with_linked_pairs(vertex,[&](const MetalStage& vs, std::span<const Bound> buffers) {
        pixels = render_bound_draw(draw,fragment,memory,writeback,vertex_user,vs,buffers);
    });
    return pixels;
}

Pixels probe_draw(const CommandEvent& draw, const WordBuffer& vertex,
                  const WordBuffer& fragment, std::span<const Snapshot> memory) {
    return render_draw(draw,vertex,fragment,memory,nullptr);
}

int replay(const char* path, uint64_t address, OutputKind kind) try {
    auto capture = decode_submission(load<uint8_t>(path, max_submission_bytes));
    validate_submission(capture);
    if (capture.origin != Origin::generated) throw Error{"generated_only", 8};
    std::vector<Snapshot> memory;
    for (const auto& r : capture.resources) memory.push_back({r.address, r.bytes});
    CommandReducer reducer([](Word r) {
        return r == 0x2cc8 || r == 0x2cc9 || r == 0x2c08 || r == 0x2c09 ||
               (r >= 0x2c0c && r < 0x2c2c) || (r >= 0x2c8c && r < 0x2cac) ||
               r == 0x2c0a || r == 0x2c0b || (r >= 0xa191 && r <= 0xa1b0) ||
               r == 0xa1b3 || r == 0xa1b4 || r == 0xa1b6 ||
               r == 0xc242 || r == 0xa1c5 || r == 0xa08e || r == 0xa08f ||
               (r >= 0xa31c && r <= 0xa31c+7*15 && (r-0xa31c)%15 == 0);
    });
    auto draws = reducer.reduce({capture.commands.words, memory});
    if (draws.size() != 1 || draws.front().offset + 3 != capture.commands.words.size())
        throw Error{"expected_single_draw", 0};
    std::optional<PixelWriteback> writeback;
    if (address) writeback.emplace(capture,address,kind);
    const auto pixels = render_draw(draws.front(),capture.vertex,capture.fragment,memory,
                                    writeback ? &*writeback : nullptr);
    if (writeback) std::cout.write(reinterpret_cast<const char*>(&writeback->value),sizeof(writeback->value));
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
                    auto ps = pixel_msl(program);
                    mode = ps.formats;
                    stage = std::move(ps);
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
            std::cout << name << ",compiled," << (pixel ? "inferred " : "") << mode << ',' << stage.reads.size() << ",\n";
        }
        return std::cout ? 0 : 1;
    }
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
}
