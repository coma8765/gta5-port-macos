#include "draw_bridge.hpp"
#include "cli_resources.hpp"
#include <charconv>

int archive_draw_main(int argc, char** argv) try {
    @autoreleasepool {
        int quadBase=-1;
        const bool reference = argc>=3 && std::string_view(argv[1])=="--wave-quad-reference";
        if (argc>=3 && (reference || std::string_view(argv[1])=="--wave-quad")) {
            auto end=argv[2]+std::strlen(argv[2]);
            auto parsed=std::from_chars(argv[2],end,quadBase);
            bridge::require_binding(parsed.ec==std::errc{} && parsed.ptr==end &&
                quadBase>=0 && quadBase<64 && !(quadBase%4), "expected aligned quad base in [0,60]");
            argc-=2;
            argv+=2;
        }
        if (argc >= 3 && std::string_view(argv[1]) == "--plans") {
            bool failed = false;
            for (int i = 2; i < argc; ++i) {
                try {
                    auto words = bridge::load_module(argv[i]);
                    const bool packed = bridge::prepare_draw_words(words,quadBase,reference);
                    spirv_cross::CompilerMSL compiler(words);
                    auto targets = bridge::require_interface(compiler,compiler.get_execution_model() == spv::ExecutionModelVertex,quadBase>=0);
                    bridge::draw_source(compiler,packed,quadBase);
                    auto plan = bridge::reflect(compiler,words);
                    bridge::require_binding(quadBase<0 || plan.image_output<0, "wave quad image store unsupported");
                    std::cout << argv[i] << " planned " << (quadBase>=0 ? "wave-quad " : "") << bridge::describe(plan) << (!plan.vertex && plan.image_output < 0 && (!targets || compiler.has_active_builtin(spv::BuiltInFragDepth,spv::StorageClassOutput)) ? " depth" : "") << " targets=" << targets << '\n';
                } catch (const std::exception& e) {
                    std::cout << argv[i] << " rejected " << e.what() << '\n';
                    failed = true;
                }
            }
            return failed ? 1 : 0;
        }
        const bool clearSentinel = argc >= 2 && std::string_view(argv[1]) == "--clear-sentinel";
        if (clearSentinel) {
            --argc;
            ++argv;
        }
        if (argc != 4) {
            std::cerr << "usage: execute_draw [--wave-quad BASE | --wave-quad-reference BASE] [--clear-sentinel] vertex.spv fragment.spv resource-directory\n";
            return 2;
        }
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) return 77;
        auto vs = bridge::prepare(device,bridge::load_module(argv[1]),true);
        auto ps = bridge::prepare(device,bridge::load_module(argv[2]),false,quadBase,reference);
        std::cerr << bridge::describe(vs.plan) << '\n' << bridge::describe(ps.plan) << '\n';
        auto vb = bridge::resources(device,vs.plan,argv[1],argv[3]);
        auto pb = bridge::resources(device,ps.plan,argv[2],argv[3]);
        auto pixels = bridge::execute_pixels(device,vs,vb,ps,pb,clearSentinel);
        return std::cout.write(reinterpret_cast<const char*>(pixels.data()),pixels.size()*sizeof(pixels.front())) ? 0 : 1;
    }
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}

#ifndef PS5_ARCHIVE_SPIRV
int main(int argc, char** argv) { return archive_draw_main(argc,argv); }
#endif
