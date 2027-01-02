// Offline adapter to the pinned AnyPS5 frontend and the project's direct Metal translators.
#include <string>
#include <cstdint>
#include <cstdlib>
#include <string_view>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <regex>
#include <stdexcept>
#include <tuple>
#include <vector>
#include "Translation/InstructionTranslator.hpp"
#include "ControlFlow/GraphBuilder.hpp"
#include "compute_request_io.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include "archive_vertex.hpp"
#include "archive_pixel.hpp"
#include "pixel_ir.hpp"
#include "geometry_front.hpp"
#ifdef CHECK_SHADER_GOLDEN
#include "golden.hpp"
#endif
using namespace ShaderRecompiler;
#include "names.hpp"

#ifdef CHECK_METAL
bool compile_metal(const std::string&, bool);
#else
bool compile_metal(const std::string&, bool) { return false; }
#endif

static std::string clean(std::string s) {
    // A compiler message can contain source and resource dumps on later lines.
    s.resize(std::min({s.size(), s.find_first_of("\r\n"), size_t{350}}));
    for (char& c : s) if (static_cast<unsigned char>(c) < 32 || c == 127) c = ' ';
    return s;
}

static std::string operand(const RdnaOperand& op) {
    std::string v = name(op.kind);
    if (op.negate) v += ":neg";
    if (op.absolute) v += ":abs";
    if (op.clamp) v += ":clamp";
    if (op.dpp) v += ":dpp";
    if (op.dpp8) v += ":dpp8";
    if (op.explicitSdwaDst || op.sdwaSel != 6) v += ":sdwa" + std::to_string(op.sdwaSel);
    if (op.sdwaSext) v += ":sext";
    if (op.opSel) v += ":sel";
    if (op.opSelHi) v += ":sel_hi";
    if (op.negateHi) v += ":neg_hi";
    if (op.omod) v += ":omod" + std::to_string(op.omod);
    return v;
}

static std::string signature(const RdnaInstruction& i) {
    std::string value;
    auto add = [&](std::string v) {
        if (!value.empty()) value += ", ";
        value += v;
    };
    const auto used = [](auto& o) {
        return o.kind != RdnaOperandKind::Unknown && o.kind != RdnaOperandKind::None;
    };
    if (used(i.destination)) add("dst=" + operand(i.destination));
    if (used(i.destination2)) add("dst2=" + operand(i.destination2));
    const RdnaOperand* src[] = {&i.source0,&i.source1,&i.source2,&i.source3};
    for (unsigned j = 0; j < 4; ++j)
        if (j < i.sourceCount || used(*src[j]))
            add("src" + std::to_string(j) + "=" + operand(*src[j]));
    if (i.is64Bit) add("64bit");
    if (i.clampResult) add("clamp");
    if (i.idxen) add("idxen");
    if (i.offen) add("offen");
    if (i.dataDwordCount > 1) add("dwords=" + std::to_string(i.dataDwordCount));
    if (i.op == RdnaOpcode::Exp) {
        add(i.exportIsCompressed ? "compressed" : "uncompressed");
        add("mask=" + std::to_string(i.exportEnableMask));
    }
    return value;
}

// Optional single-allocation inspection for generated fixtures. The normal
// batch protocol never includes translated source or register contents.
static archive_graphics::PixelRequest inspect_pixel(const std::string& path) {
    if (path == "-") return {};
    std::ifstream input(path);
    if (!input) throw std::runtime_error("missing pixel state file");
    std::map<unsigned,unsigned> regs;
    std::array<unsigned,32> varyings{};
    std::string kind;
    unsigned index, value;
    while (input >> kind) {
        if (!(input >> std::hex >> index >> value)) throw std::runtime_error("invalid pixel state");
        if (kind == "vertex" && index < 32 && value <= 15) varyings[index] = value;
        else if (kind != "reg" || !regs.emplace(index,value).second)
            throw std::runtime_error("invalid pixel state entry");
    }
    auto get = [&](unsigned reg) -> std::optional<unsigned> {
        if (regs.contains(reg)) return regs.at(reg);
        return std::nullopt;
    };
    return archive_graphics::pixel_request(get,varyings);
}

static archive_graphics::MetalStage inspect_vertex(const RdnaProgram& program, const char* vertex_state) {
    uint64_t base{};
    std::vector<uint32_t> users;
    if (std::string_view(vertex_state) != "-") {
        std::ifstream state(vertex_state, std::ios::binary | std::ios::ate);
        const std::streamoff bytes = state.tellg();
        if (bytes < 8 || bytes > 8 + 32*4 || bytes % 4)
            throw std::runtime_error("invalid vertex state length");
        users.resize((bytes-8)/4);
        state.seekg(0);
        if (!state.read(reinterpret_cast<char*>(&base),8) ||
            (!users.empty() && !state.read(reinterpret_cast<char*>(users.data()),bytes-8)))
            throw std::runtime_error("short vertex state");
    }
    const ps5::gpu::Snapshot fixture{base,{reinterpret_cast<const uint8_t*>(program.code.data()),
                                           program.code.size_bytes()}};
    auto stage = archive_graphics::vertex_msl(program, {base,users,{},{&fixture,1}});
    for (unsigned n = 0; n < stage.varyings.size(); ++n)
        if (stage.varyings[n]) std::cout << "varying " << n << ' ' << stage.varyings[n] << '\n';
    std::cout << stage.source;
    return stage;
}

#include "steps.hpp"
#include "history.hpp"

struct Shader {
    bool steps = false;
    bool fingerprints = false;
    std::string file;
    bool pixel, compute;
    std::vector<uint32_t> words;
    RdnaProgram program;
    std::optional<compute_calls::Request> request;
    std::optional<uint32_t> geometry_users;

    void line(std::string phase, std::string status, std::string detail = "",
              const std::exception* error = nullptr, const RdnaInstruction* hit = nullptr,
              const compute_calls::Link* link = nullptr) const {
        std::string pc, op, family, args, mentioned;
        if (error) {
            detail = clean(error->what());
            if (steps) {
                if (auto rejection = dynamic_cast<const archive_graphics::LoweringError*>(error)) {
                    const auto& site = rejection->site;
                    detail += " [" + std::filesystem::path(site.file_name()).filename().string() +
                              ":" + std::to_string(site.line()) + "]";
                }
            }
            static const std::regex at(R"((?:at byte |program counter |pc=)(0x[0-9a-fA-F]+|[0-9]+))");
            std::smatch match;
            if (std::regex_search(detail,match,at)) {
                auto offset = std::strtoull(match[1].str().c_str(),nullptr,0);
                const auto& active = link && !link->decoded.instructions.empty() ? link->decoded : program;
                if (offset < active.code.size_bytes()) {
                    pc = std::to_string(offset);
                    for (const auto& i: active.instructions)
                        if (i.programCounter == offset) { hit = &i; break; }
                }
            }
            if (link && link->missing) detail += std::string(" (") + link->missing + ")";
            if (auto unsupported = dynamic_cast<const UnsupportedInstructionError*>(error)) {
                if (unsupported->encoding) family = unsupported->encoding;
                if (unsupported->opcodeValue >= 0) op = std::to_string(unsupported->opcodeValue);
            }
        }
        if (hit) {
            pc = std::to_string(hit->programCounter);
            op = name(hit->op);
            family = name(hit->family);
            args = signature(*hit);
            if (phase == "direct_msl")
                mentioned = (pixel ? mentioned_pixel(hit->op) : mentioned_vertex(hit->op)) ? "yes" : "no";
        }
        std::cout << "R\t" << file << '\t' << phase << '\t' << status << '\t' << pc << '\t'
                  << op << '\t' << family << '\t' << args << '\t' << mentioned << '\t' << clean(detail) << '\n';
    }

    void translate(unsigned wave, const ShaderPixelInputInfo& fragment) const {
        auto phase = "ir" + std::to_string(wave);
        compute_calls::Link link;
        ControlFlowGraph cfg;
        try {
            if (request) {
                auto ir = link.translate(program, *request, wave, [&](const auto& site) {
                    compute_calls::report(file, phase, site);
                });
                if (ir.Blocks().empty()) throw std::runtime_error("empty IR");
                line(phase,"ok",std::to_string(ir.Blocks().size()));
                return;
            }
            cfg = GraphBuilder{}.Build(program);
            TranslateOptions options;
            options.waveSize = wave;
            ShaderVertexInputInfo vertex{};
            ShaderComputeInputInfo kernel{};
            if (pixel) {
                options.stage = ShaderStageKind::Pixel;
                options.inputInfo.pixel = &fragment;
            } else if (compute) {
                options.stage = ShaderStageKind::Compute;
                options.inputInfo.compute = &kernel;
            } else {
                options.stage = ShaderStageKind::Vertex;
                options.userDataBaseRegister = 8;
                if (geometry_users) options.userDataCount = *geometry_users;
                options.inputInfo.vertex = &vertex;
            }
            auto ir = InstructionTranslator{}.Translate(program, cfg, options);
            if (ir.Blocks().empty()) throw std::runtime_error("empty IR");
#ifdef CHECK_SHADER_GOLDEN
            if (fingerprints) {
                line(phase,"ok",ps5::runtime::source_sha256(ProgramToString(ir)));
                return;
            }
#endif
            line(phase,"ok",std::to_string(ir.Blocks().size()));
        } catch (const std::exception& e) {
            const auto* hit = pixel ? pixel_draws::interpolation_site(program, cfg, e.what()) : nullptr;
            line(phase,"failed","",&e,hit,&link);
        }
    }

    void analyze(const std::filesystem::path& input, bool metal, const char* inspect = nullptr,
                 bool vertex = false, bool original = false) {
        file = input.filename().string();
        pixel = file.starts_with("pixel-");
        const bool primitive = file.starts_with("primitive-") || file.starts_with("vertex-");
        if (inspect && !(vertex ? primitive : pixel))
            throw std::runtime_error(vertex ? "vertex stage required" : "pixel stage required");
        compute = file.starts_with("compute-");
        const bool half = file.starts_with("gs_front-") || file.starts_with("gs_back-");
        if (!pixel && !compute && !half && !primitive)
            throw std::runtime_error("stage missing");
        std::ifstream stream(input, std::ios::binary | std::ios::ate);
        auto bytes = static_cast<std::streamoff>(stream.tellg());
        stream.seekg(0);
        if (compute && input.extension() == ".ps5c") {
            request = compute_calls::read(stream, bytes);
            words = request->programs.at(request->caller());
        } else {
            if (bytes < 4 || bytes > 524288 || bytes%4) throw std::runtime_error("invalid shader length");
            words.resize(bytes/4);
            if (!stream.read(reinterpret_cast<char*>(words.data()),bytes)) throw std::runtime_error("short input");
        }
        if (original) {
            if (!file.starts_with("gs_front-")) throw std::runtime_error("front stage required");
            geometry::Image record(65536 + bytes + 1);
            std::cin.read(reinterpret_cast<char*>(record.data()),record.size());
            if (!std::cin.eof()) throw std::runtime_error("invalid front record");
            record.resize(std::cin.gcount());
            size_t extent;
            program = geometry::original_front(record,words,extent);
            std::cout << "front " << extent << ' ' << program.code.size_bytes()-4 << '\n';
            report_program(false,true);
            return;
        }
        analyze_words(metal,half,inspect);
    }

    void analyze_words(bool metal, bool half, const char* inspect = nullptr,
                       const pixel_draws::Draw* draw = nullptr) {
        try {
            DecodeRdnaProgram(words,program);
            if (program.instructions.empty()) throw std::runtime_error("empty shader");
        } catch (const std::exception& e) { line("decode","failed","",&e); return; }
        report_program(metal,half,inspect,draw);
    }

    void report_program(bool metal, bool half, const char* inspect = nullptr,
                        const pixel_draws::Draw* draw = nullptr) {
        using Key = std::tuple<std::string,std::string,std::string>;
        std::map<Key,size_t> counts;
        bool rejected = false;
        for (const auto& i : program.instructions) {
            if (i.op == RdnaOpcode::Invalid || i.op == RdnaOpcode::Unsupported ||
                i.op == RdnaOpcode::Unknown || !i.unsupportedReason.empty()) {
                auto why = i.unsupportedReason.empty() ? "unsupported RDNA instruction" :
                           std::string(i.unsupportedReason);
                line("decode","failed",why,nullptr,&i);
                rejected = true;
            }
            if (steps) shader_steps::describe(i, pixel);
            else counts[{name(i.family),name(i.op),signature(i)}]++;
        }
        if (rejected) return;
        for (const auto& [key,count] : counts) {
            auto& [family,op,args] = key;
            std::cout << "I\t" << file << '\t' << family << '\t' << op << '\t' << args << '\t' << count << '\n';
        }
        line("decode","ok",std::to_string(program.instructions.size()));
        if (half) {
            for (auto phase : {"ir32", "ir64", "direct_msl", "metal"})
                line(phase, "not_applicable", "split geometry allocation requires verified fusion"
                     " in one PS5S snapshot (front/back headers, fused primitive header and code,"
                     " RSRC1/RSRC2 and USER_SGPR counts, relocated ES/GS entries, S6 handoff and padding)");
            return;
        }
        const auto fragment = draw ? pixel_draws::interpolation(*draw) : ShaderPixelInputInfo{};
        translate(32, fragment);
        translate(64, fragment);
        if (geometry_users) {
            line("direct_msl","not_applicable");
            line("metal","not_applicable");
            return;
        }
        if (compute) { line("direct_msl","not_applicable"); line("metal","not_applicable"); return; }
        archive_graphics::MetalStage stage;
#ifdef CHECK_SHADER_GOLDEN
        golden::Interface layout;
#endif
        try {
            std::string mode = "0";
            if (pixel) {
                const auto request = draw ? draw->request() : inspect ? inspect_pixel(inspect) : archive_graphics::PixelRequest{};
                auto ps = archive_graphics::pixel_msl(program,request);
#ifdef CHECK_SHADER_GOLDEN
                layout = {ps.formats, ps.write_mask, ps.flat_inputs};
#endif
                if (draw && ps.specialized())
                    archive_graphics::bind(ps.reads,request.users,request.memory);
                mode = (request.formats ? "requested " : "inferred ") + std::to_string(ps.formats);
                if (draw) mode += " write_mask " + std::to_string(ps.write_mask);
                if (inspect) {
                    // Metal slots alone cannot distinguish a change in the guest descriptors.
                    const auto root = [](const archive_graphics::DescriptorRef& ref) {
                        return ref.load == -1 && ref.computed.empty() ? std::to_string(ref.word) : "-";
                    };
                    for (size_t slot = 0; slot < ps.samples.size(); ++slot) {
                        const auto& sample = ps.samples[slot];
                        std::cout << "sample " << slot << ' ' << root(sample.image) << ' '
                                  << (sample.load ? "-" : root(sample.sampler)) << '\n';
                    }
                    std::cout << "write_mask " << ps.write_mask << '\n' << ps.source;
                }
                stage = std::move(ps);
                const auto volumes = std::ranges::count_if(stage.samples, [](auto& s){ return s.volume; });
                std::cout << "B\t" << file << '\t' << stage.user_words << '\t' << volumes << '\n';
            } else if (inspect) {
                stage = inspect_vertex(program,inspect);
            } else stage = archive_graphics::vertex_msl(program);
#ifdef CHECK_SHADER_GOLDEN
            if (fingerprints) mode = ps5::runtime::source_sha256(stage.source) + " " + layout.digest(stage);
#endif
            line("direct_msl","ok",mode);
        } catch (const ps5::gpu::Error& e) {
            const std::runtime_error failure(e.reason);
            line("direct_msl","failed","",&failure);
            return;
        } catch (const std::exception& e) { line("direct_msl","failed","",&e); return; }
        if (!metal) { line("metal","skipped"); return; }
        try {
#if defined(CHECK_SHADER_GOLDEN) && defined(CHECK_METAL)
            if (fingerprints) {
                auto pixels = golden::draw(stage, layout, pixel);
                line("metal",pixels.empty() ? "unavailable" : "ok",pixels);
                return;
            }
#endif
            line("metal",compile_metal(stage.source,pixel) ? "ok" : "unavailable");
        } catch (const std::exception& e) { line("metal","failed","",&e); }
    }
};

void scan_embedded(const std::filesystem::path& path);
namespace geometry { std::vector<uint32_t> link(uint32_t& user_words); }

#ifdef CHECK_COMPUTE_FIXTURE
#include "compute_calls_test.hpp"
#endif

#ifdef CHECK_SHADER_GOLDEN
#include "draw.hpp"
#endif

int main(int argc,char** argv) {
#ifdef CHECK_SHADER_GOLDEN
    if (argc == 9 && (std::string_view(argv[1]) == "--metal" || std::string_view(argv[1]) == "--no-metal") &&
        std::string_view(argv[2]) == "--golden-draw") return golden::run_draw(argv,clean);
#endif
    if (argc == 5 && std::string_view(argv[1]) == "--no-metal" &&
        std::string_view(argv[2]) == "--steps-submission" && std::string_view(argv[3]) == "--history") {
        using namespace ps5::gpu;
        try {
            std::vector<uint8_t> bytes(max_submission_bytes + 1);
            std::cin.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
            bytes.resize(std::cin.gcount());
            const auto events = OfflineHistory::reduce(argv[4], bytes);
            size_t draws = 0;
            for (const auto& item : events)
                if (const auto* event = std::get_if<CommandEvent>(&item); event && event->is_reduced_draw())
                    ++draws;
            std::cout << "reduced\t" << draws << '\n';
        } catch (const Error& e) {
            std::cout << "blocked\t" << e.offset << '\t' << clean(e.reason) << '\n';
        } catch (const offline::SyncDecodeError& e) {
            std::cout << "blocked\t" << e.offset << "\tunproven_queue_history\n";
        } catch (const std::exception&) {
            std::cerr << "history read failed\n";
            return 2;
        }
        return std::cout ? 0 : 2;
    }
    if (argc == 3 && std::string_view(argv[1]) == "--no-metal" &&
        std::string_view(argv[2]) == "--steps-submission") {
        try { shader_steps::check_submission(); }
        catch (const std::exception& e) { std::cerr << clean(e.what()) << '\n'; return 2; }
        return std::cout ? 0 : 2;
    }
    if (argc >= 4 && std::string_view(argv[1]) == "--no-metal" &&
        std::string_view(argv[2]) == "--steps") {
        for (int n = 3; n < argc; ++n) {
            try {
                Shader shader;
                shader.steps = true;
                shader.analyze(argv[n], false);
                std::cout << "END\t" << shader.file << std::endl;
            } catch (const std::exception& e) {
                std::cerr << clean(e.what()) << '\n';
                return 1;
            }
        }
        return 0;
    }
    if (argc == 4 && std::string_view(argv[1]) == "--no-metal" &&
        std::string_view(argv[2]) == "--pixel-draws") {
        try {
            pixel_draws::analyze(argv[3], [](const auto& draw, size_t index) {
                Shader shader{};
                shader.file = "pixel-" + std::to_string(index) + "-" + std::to_string(draw.word);
                shader.pixel = true;
                shader.words = draw.code(index);
                shader.analyze_words(false,false,nullptr,&draw);
                std::cout << "END\t" << shader.file << '\n';
            });
            return std::cout ? 0 : 2;
        } catch (const ps5::gpu::Error& e) { std::cerr << e.reason << '\n'; return 2; }
          catch (const std::exception& e) { std::cerr << clean(e.what()) << '\n'; return 2; }
    }
#ifdef CHECK_COMPUTE_FIXTURE
    if (argc == 4 && std::string_view(argv[1]) == "--no-metal" &&
        std::string_view(argv[2]) == "--check-compute-fixture") {
        try { compute_calls::check_fixture(argv[3]); return 0; }
        catch (const std::exception& e) { std::cerr << clean(e.what()) << '\n'; return 2; }
    }
#endif
    if (argc == 3 && std::string_view(argv[1]) == "--no-metal" &&
        std::string_view(argv[2]) == "--geometry") {
        Shader linked{};
        linked.file = "gs_linked";
        try {
            linked.words = geometry::link(linked.geometry_users.emplace());
        } catch (const std::exception& e) {
            std::cout << "unproven " << clean(e.what()) << '\n';
            return std::cout ? 0 : 2;
        }
        linked.analyze_words(false,false);
        std::cout << "END\tgs_linked\n";
        return std::cout ? 0 : 2;
    }
    if (argc == 3 && std::string_view(argv[1]) == "--embedded") {
        try {
            scan_embedded(argv[2]);
            return std::cout ? 0 : 2;
        } catch (const std::exception& e) {
            std::cerr << clean(e.what()) << '\n';
            return 2;
        }
    }
    if (argc < 3 || (std::string_view(argv[1]) != "--metal" &&
                     std::string_view(argv[1]) != "--no-metal")) return 2;
    const bool original = std::string_view(argv[2]) == "--front-record";
    if (original && (argc != 4 || std::string_view(argv[1]) != "--no-metal")) return 2;
    const bool vertex = std::string_view(argv[2]) == "--vertex-inspect";
    const bool inspect = argc == 5 && std::string_view(argv[1]) == "--no-metal" &&
                         (vertex || std::string_view(argv[2]) == "--pixel-inspect");
    bool fingerprints = false;
#ifdef CHECK_SHADER_GOLDEN
    fingerprints = argc >= 4 && std::string_view(argv[2]) == "--golden";
#endif
    for (int i=inspect ? 4 : (original || fingerprints) ? 3 : 2; i<argc; ++i) {
        try {
            Shader shader{};
            shader.fingerprints = fingerprints;
            shader.analyze(argv[i],std::string_view(argv[1]) == "--metal",inspect ? argv[3] : nullptr,vertex,original);
            std::cout << "END\t" << std::filesystem::path(argv[i]).filename().string() << std::endl;
        } catch (const std::exception& e) { std::cerr << clean(e.what()) << '\n'; return 2; }
    }
}
