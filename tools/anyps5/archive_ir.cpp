// Optional standalone diagnostic against the pinned AnyPS5 frontend.
// Default stage structures exercise IR construction only. No draw is inferred.
#include "Translation/InstructionTranslator.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include "ControlFlow/GraphBuilder.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

using namespace ShaderRecompiler;

static void probe(const std::filesystem::path& file, unsigned wave) {
    const auto name = file.filename().string();
    const bool pixel = name.starts_with("pixel-");
    if (!pixel && !name.starts_with("primitive-"))
        throw std::runtime_error("unknown stage");
    std::ifstream input(file, std::ios::binary | std::ios::ate);
    const std::streamoff size = input.tellg();
    if (size <= 0 || size > 524288 || size % 16)
        throw std::runtime_error("invalid allocation");
    std::vector<std::uint32_t> code(size / 4);
    input.seekg(0);
    if (!input.read(reinterpret_cast<char*>(code.data()), size))
        throw std::runtime_error("short allocation");
    auto program = RdnaInstructionDecoder{}.Decode(code);
    if (program.instructions.empty()) throw std::runtime_error("empty program");
    for (const auto& inst : program.instructions)
        if (inst.op == RdnaOpcode::Unsupported || inst.op == RdnaOpcode::Invalid)
            throw std::runtime_error("unsupported operation at " + std::to_string(inst.programCounter));
    auto cfg = GraphBuilder{}.Build(program);
    TranslateOptions options;
    options.waveSize = wave;
    ShaderVertexInputInfo vertex{};
    ShaderPixelInputInfo fragment{};
    if (pixel) {
        options.stage = ShaderStageKind::Pixel;
        options.inputInfo.pixel = &fragment;
    } else {
        options.stage = ShaderStageKind::Vertex;
        options.userDataBaseRegister = 8;
        options.inputInfo.vertex = &vertex;
    }
    auto ir = InstructionTranslator{}.Translate(program, cfg, options);
    if (ir.Blocks().empty()) throw std::runtime_error("empty IR");
    std::cout << name << ',' << wave << ',' << program.instructions.size()
              << ',' << ir.Blocks().size() << '\n';
}

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    bool failed = false;
    std::cout << "file,wave_size,instructions,ir_blocks\n";
    for (int i = 1; i < argc; ++i) {
        for (unsigned wave : {32u, 64u}) {
            try {
                probe(argv[i], wave);
            } catch (const std::exception& e) {
                failed = true;
                std::cerr << argv[i] << " wave" << wave << " " << e.what() << '\n';
            }
        }
    }
    return failed ? 1 : 0;
}
