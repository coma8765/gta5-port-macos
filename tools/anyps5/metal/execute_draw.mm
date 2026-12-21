#include "draw_bridge.hpp"
#include <filesystem>

namespace {
namespace fs = std::filesystem;
using namespace bridge;

Bindings resources(id<MTLDevice> device, const Plan& plan, fs::path path, const fs::path& dir) {
    Bindings out;
    const std::string prefix = plan.vertex ? "vertex." : "fragment.";
    for (int i = 0; i < int(plan.bytes.size()); ++i) {
        if (!plan.bytes[i]) continue;
        const bool push = i == plan.push;
        auto file = (push || i == plan.data) ? path : dir / (prefix+"buffer."+std::to_string(i));
        if (push) file.replace_extension(".push");
        if (i == plan.data) file.replace_extension(".data");
        std::ifstream f(file, std::ios::binary | std::ios::ate);
        const std::streamoff size = f.tellg();
        require_binding(size > 0 && size <= 64*1024*1024 && !(size%4) &&
                        (!push || size_t(size) == plan.bytes[i]), "missing or invalid "+file.string());
        const auto bytes = push ? plan.bytes[i] : size_t(size);
        auto b = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
        require_binding(b && f.seekg(0).read(static_cast<char*>(b.contents),size), "buffer read failed");
        out.buffers[i] = b;
    }
    if (plan.sample_count_word >= 0) {
        require_binding(plan.push >= 0 && unsigned(plan.sample_count_word) < plan.bytes[plan.push]/4,
                        "missing sample-count descriptor");
        auto words = static_cast<const uint32_t*>(out.buffers[plan.push].contents);
        out.verified_sample_limit = 1u << ((words[plan.sample_count_word] >> 16) & 15u);
    }
    for (unsigned i = 0; i < plan.textures.size(); ++i) {
        if (!plan.textures[i]) continue;
        auto file = dir / (prefix+"texture."+std::to_string(i));
        std::ifstream f(file, std::ios::binary);
        constexpr auto row = extent * 4;
        constexpr auto plane = row * extent;
        if (plan.texture_types[i] == MTLTextureType2DMultisample) {
            f.seekg(0,std::ios::end);
            const std::streamoff bytes = f.tellg();
            require_binding(bytes > 0 && bytes <= 8*plane && bytes%plane == 0 &&
                            bytes/plane >= plan.minimum_samples, "missing or short MSAA planes");
            auto planes = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
            require_binding(planes && f.seekg(0).read(static_cast<char*>(planes.contents),bytes),
                            "cannot read MSAA planes");
            out.textures[i] = upload_samples(device,planes,extent,unsigned(bytes/plane));
            continue;
        }
        auto td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                    width:extent height:extent mipmapped:NO];
        td.textureType = plan.texture_types[i];
        if (td.textureType == MTLTextureType2DArray) td.arrayLength = extent;
        if (td.textureType == MTLTextureType3D) td.depth = extent;
        td.storageMode = MTLStorageModeShared;
        td.usage = MTLTextureUsageShaderRead;
        if (plan.selectors[i]) {
            std::array<uint32_t,extent*extent> selectors;
            require_binding(f.read(reinterpret_cast<char*>(selectors.data()),sizeof(selectors)) &&
                            f.peek() == EOF, "expected packed R32Float sample map");
            out.verified_sample_limit = std::max(out.verified_sample_limit,
                                                 sample_limit(selectors,plan.selectors[i]));
            td.pixelFormat = MTLPixelFormatR32Float;
            auto map = [device newTextureWithDescriptor:td];
            require_binding(map != nil, "sample map allocation failed");
            [map replaceRegion:MTLRegionMake2D(0,0,extent,extent) mipmapLevel:0
                     withBytes:selectors.data() bytesPerRow:row];
            out.textures[i] = map;
            continue;
        }
        // CLI fixtures are tightly packed RGBA8, increasing layer or Z.
        std::vector<uint8_t> rgba(plane * td.arrayLength * td.depth);
        require_binding(f.read(reinterpret_cast<char*>(rgba.data()),rgba.size()) && f.peek() == EOF,
                        "missing or invalid "+file.string());
        auto texture = [device newTextureWithDescriptor:td];
        require_binding(texture != nil, "cannot allocate "+file.string());
        for (NSUInteger layer = 0; layer < td.arrayLength; ++layer)
            [texture replaceRegion:MTLRegionMake3D(0,0,0,extent,extent,td.depth)
                       mipmapLevel:0 slice:layer withBytes:rgba.data()+layer*plane
                       bytesPerRow:row bytesPerImage:td.depth > 1 ? plane : 0];
        out.textures[i] = texture;
    }
    for (unsigned i = 0; i < plan.samplers.size(); ++i) {
        if (!plan.samplers[i]) continue;
        auto s = [MTLSamplerDescriptor new];
        s.minFilter = s.magFilter = MTLSamplerMinMagFilterNearest;
        s.sAddressMode = s.tAddressMode = MTLSamplerAddressModeClampToEdge;
        s.normalizedCoordinates = YES;
        out.samplers[i] = [device newSamplerStateWithDescriptor:s];
    }
    return out;
}
}

int archive_draw_main(int argc, char** argv) try {
    @autoreleasepool {
        if (argc >= 3 && std::string_view(argv[1]) == "--plans") {
            bool failed = false;
            for (int i = 2; i < argc; ++i) {
                try {
                    auto words = bridge::load_module(argv[i]);
                    bridge::check_draw_profile(words);
                    spirv_cross::CompilerMSL compiler(words);
                    auto targets = bridge::require_interface(compiler,compiler.get_execution_model() == spv::ExecutionModelVertex);
                    bridge::translate(compiler);
                    auto plan = bridge::reflect(compiler,words);
                    std::cout << argv[i] << " planned " << bridge::describe(plan) << (!plan.vertex && !targets && plan.image_output < 0 ? " depth" : "") << " targets=" << targets << '\n';
                } catch (const std::exception& e) {
                    std::cout << argv[i] << " rejected " << e.what() << '\n';
                    failed = true;
                }
            }
            return failed ? 1 : 0;
        }
        if (argc != 4) {
            std::cerr << "usage: execute_draw vertex.spv fragment.spv resource-directory\n";
            return 2;
        }
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        auto vs = bridge::prepare(device,bridge::load_module(argv[1]),true);
        auto ps = bridge::prepare(device,bridge::load_module(argv[2]),false);
        std::cerr << bridge::describe(vs.plan) << '\n' << bridge::describe(ps.plan) << '\n';
        auto vb = resources(device,vs.plan,argv[1],argv[3]);
        auto pb = resources(device,ps.plan,argv[2],argv[3]);
        auto pixels = bridge::execute_pixels(device,vs,vb,ps,pb);
        return std::cout.write(reinterpret_cast<const char*>(pixels.data()),pixels.size()*sizeof(pixels.front())) ? 0 : 1;
    }
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}

#ifndef PS5_ARCHIVE_SPIRV
int main(int argc, char** argv) { return archive_draw_main(argc,argv); }
#endif
