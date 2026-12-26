#include "procedural_submission.hpp"
#include "gpu/draw_requirements.hpp"
#include "gpu/shader/procedural_msl.hpp"
#include "../../experiments/live/shader_projection.hpp"
#include <iostream>

namespace {
using namespace ps5::gpu;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

SubmissionCapture make_capture(const auto& shader) {
    auto capture = observed_fixture();
    set_procedural_submission(capture);
    auto& bytes = std::ranges::find(capture.resources, 0x300040000, &Resource::address)->bytes;
    static_assert(sizeof(shader) == sizeof(procedural_fixture));
    std::memcpy(bytes.data(), shader.data(), sizeof(shader));
    // Supply live user SGPR counts without moving the embedded barrier labels.
    auto& words = capture.commands.words;
    for (size_t i = 0; i < words.size(); i += ((words[i] >> 16) & 0x3fff) + 2) {
        if (words[i] != 0xc0036300) continue;
        auto table = std::ranges::find(capture.resources, words[i+1], &Resource::address);
        check(table != capture.resources.end(), "missing SH table");
        const Word counts[]{0x8b, 24, 0xb, words[i+1] == 0x30000 ? 40u : 24u};
        const auto size = table->bytes.size();
        table->bytes.resize(size + sizeof(counts));
        std::memcpy(table->bytes.data()+size, counts, sizeof(counts));
        words[i+4] += 2;
    }
    return decode_submission(encode_submission(capture));
}

void verify() {
    const auto capture = make_capture(capped_ramp);
    const auto plan = draw_requirements(capture);
    check(plan.draws.size() == 3 && plan.draws.front().parameters && plan.draws.front().phase,
          "missing procedural inputs");
    const auto projected = ps5::runtime::live_profile::project_shaders(capture, std::array<size_t,1>{0});
    std::vector<Snapshot> memory;
    for (const auto& r : projected.resources) memory.push_back({r.address, r.bytes});
    const auto frame = CommandReducer{}.reduce_frame({projected.commands.words, memory},
                                                     projected.commands.address, FramePolicy::generic);
    unsigned fills = 0, draws = 0;
    for (const auto& event : frame.events) {
        const auto* cmd = std::get_if<CommandEvent>(&event);
        if (!cmd) continue;
        if (cmd->kind == CommandKind::dispatch) { ++fills; continue; }
        ++draws;
        check(cmd->offset == plan.draws.front().offset && fills == 4, "projection changed ordering");
        const auto fragment = resolve_draw_fragment(projected, *cmd, cmd->require(0xa1b6));
        check(std::ranges::equal(fragment.code.words, capped_ramp), "wrong registered shader");
        const auto& program = std::get<ProceduralProgram>(fragment.graph);
        program.validate_inputs({2,4,0.125f},{1,1});
        const auto msl = emit_procedural(program);
        auto id = [&](size_t pc, FloatOp op) {
            auto nodes = program.nodes();
            auto it = std::ranges::find_if(nodes, [&](auto n){ return n.offset == pc && n.op == op; });
            check(it != nodes.end(), "missing graph definition");
            return graph_detail::variable(1 + (it - nodes.begin()));
        };
        auto contains = [&](std::string line) { check(msl.find(line) != std::string::npos, line.c_str()); };
        const auto u = id(16,FloatOp::u), v = id(17,FloatOp::v);
        contains(id(35,FloatOp::subtract) + " = " + v + " - " + id(35,FloatOp::constant) + ";");
        contains("bool " + id(42,FloatOp::less) + " = " + u + " < " + v + ";");
        contains(id(46,FloatOp::minimum) + " = min(" + id(46,FloatOp::constant) + ", " +
                 id(45,FloatOp::add) + ");");
        contains("image.sample(state, uv).rgb");
    }
    check(draws == 1, "projection failed to isolate first draw");
}

void reject(size_t pc, Word word, std::string_view reason) {
    auto code = capped_ramp;
    code[pc] = word;
    try {
        (void)draw_requirements(make_capture(code));
    } catch (const Error& e) {
        if (e.offset == pc && e.reason == reason && e.stage && std::string_view(e.stage) == "fragment") return;
        throw;
    }
    throw std::runtime_error("accepted invalid shader");
}
}

int main() try {
    verify();
    reject(35, 0x0a263ef0, "invalid_procedural_source"); // undefined v31
    reject(42, 0x7c020f1f, "invalid_procedural_source");
    reject(46, 0x1e1c1c6a, "invalid_procedural_operand"); // VCC_LO overwritten by CMP
    reject(46, 0x1e1c1cff, "invalid_procedural_literal");
} catch (const ps5::gpu::Error& e) {
    std::cerr << e.reason << " at " << e.offset << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
