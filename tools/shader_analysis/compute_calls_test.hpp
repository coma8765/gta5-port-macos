#pragma once
#include "compute_request_io.hpp"
#include "Translation/InstructionTranslator.hpp"

namespace compute_calls {
// Static check of the generated s6 = immediate, return, s8 = s6 fixture only.
inline void check_fixture(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary | std::ios::ate);
    const std::streamoff size = stream.tellg();
    stream.seekg(0);
    const auto request = read(stream, size);
    auto check = [](bool valid) {
        if (!valid) throw std::runtime_error("compute fixture mismatch");
    };
    stream.seekg(0);
    std::vector<uint8_t> bytes(size);
    check(bool(stream.read(reinterpret_cast<char*>(bytes.data()), size)));
    const auto packet = ps5::gpu::decode_submission(std::span(bytes).subspan(Request::prefix));
    check(Request::encode(packet) == bytes);
    RdnaProgram caller;
    DecodeRdnaProgram(request.programs.at(request.caller()), caller);
    const bool copied = request.users() == 6;
    const unsigned pc = copied ? 116 : 0;
    const unsigned pair = copied ? 14 : 4;
    const unsigned user = copied ? 4 : 0;
    const auto& callee = request.programs.at(request.pointer(user));
    check(callee.size() == 2 && (callee[0] == 0xbe8603aa || callee[0] == 0xbe8603ab));
    const unsigned expected = callee[0] - 0xbe860380;
    for (unsigned wave : {32u, 64u}) {
        Link link;
        auto ir = link.translate(caller, request, wave, [&](const Site& site) {
            check(site.call.programCounter == pc && site.call.linkRegister == pair &&
                  site.source == (copied ? pair : 0) && site.call.userDataRegister == user && site.bytes == 8);
        });
        check(link.sites.size() == 1 && ir.WaveSize() == wave);
        // The translator creates a prologue followed by blocks in CFG
        // order. Follow the IR edges, not lexical instruction order.
        check(ir.Blocks().size() == 4);
        auto* block = ir.Blocks().front().get();
        unsigned links = 0;
        std::optional<uint32_t> returned, observed;
        for (unsigned step = 0; step < 4; ++step) {
            for (auto* v : block->Instructions()) {
                if (v->Opcode() != IrOpcode::SetScalarRegister) continue;
                const auto dst = v->Argument(0)->Register().index;
                const auto* value = v->Argument(1);
                if (dst == pair || dst == pair + 1) {
                    if (copied && step == 1 && value->Opcode() == IrOpcode::GetScalarRegister) {
                        check(value->Argument(0)->Register().index == user + dst - pair);
                        continue;
                    }
                    check(step == 1 && value->Opcode() == IrOpcode::CompositeExtractU64 &&
                          value->Argument(1)->ImmediateU32() == dst - pair);
                    const auto* sum = value->Argument(0);
                    check(sum->Opcode() == IrOpcode::IAdd64 &&
                          sum->Argument(0)->Opcode() == IrOpcode::GetShaderBase &&
                          sum->Argument(1)->ImmediateU64() == pc + 4);
                    links |= 1u << (dst - pair);
                } else if (dst == 6) {
                    check(step == 2 && value->HasImmediate());
                    returned = value->ImmediateU32();
                } else if (dst == 8) {
                    check(step == 3 && value->Opcode() == IrOpcode::GetScalarRegister &&
                          value->Argument(0)->Register().index == 6);
                    observed = returned;
                }
            }
            if (step == 3) check(block->Successors().empty());
            else {
                check(block->Successors().size() == 1);
                block = block->Successors().front();
            }
        }
        check(links == 3 && observed == expected);
    }
}
}
