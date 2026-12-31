#pragma once

#include "../../experiments/live/scoped_compute_request.hpp"
#include "ControlFlow/GraphBuilder.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include "Translation/InstructionTranslator.hpp"

namespace compute_calls {
using namespace ShaderRecompiler;
using Request = ps5::runtime::live_profile::ScopedComputeRequest;

struct Site {
    UserDataCall call;
    uint32_t source;
    uint32_t bytes;
    std::string digest;
};

inline std::string identity(std::span<const uint32_t> words) {
    std::array<uint8_t, CC_SHA256_DIGEST_LENGTH> hash;
    CC_SHA256(words.data(), CC_LONG(words.size_bytes()), hash.data());
    std::string result;
    for (auto byte : hash) {
        constexpr char hex[] = "0123456789abcdef";
        result += hex[byte >> 4];
        result += hex[byte & 15];
    }
    return result;
}

// Own the linked words as long as the decoder and translator borrow them.
// Re-run register provenance for each wave. Never mutate the inventory code.
struct Link {
    std::vector<uint32_t> words;
    RdnaProgram decoded;
    std::vector<Site> sites;
    SwappcInfo info{};
    const char* missing = nullptr;

    IrProgram translate(const RdnaProgram& caller, const Request& request, unsigned wave,
                        auto&& linked) {
        if (!std::ranges::equal(caller.code, request.programs.at(request.caller())))
            throw std::invalid_argument("stale compute caller");
        const auto& input = prepare(caller, request, wave);
        const auto cfg = GraphBuilder{}.Build(input, &info);
        for (const auto& site : sites) linked(site);
        ShaderComputeInputInfo kernel{};
        TranslateOptions options;
        options.stage = ShaderStageKind::Compute;
        options.inputInfo.compute = &kernel;
        options.userDataCount = info.userDataCount;
        options.waveSize = wave;
        return InstructionTranslator{}.Translate(input, cfg, options);
    }

private:
    const RdnaProgram& prepare(const RdnaProgram& caller, const Request& request, unsigned wave) {
        sites.clear();
        decoded = {};
        missing = nullptr;
        info.userDataCount = request.users();
        info.waveSize = wave;
        const auto first = UnresolvableSwappcTarget(caller, &info);
        if (!first) return caller;

        const auto calls = FindUserDataCalls(caller, info);
        if (calls.empty() || calls.front().programCounter != *first) {
            missing = "unproven_user_pair";
            return caller;
        }
        std::vector<std::vector<uint32_t>> callees;
        size_t total = caller.code.size();
        for (const auto& call : calls) {
            const auto pc = call.programCounter;
            const auto* instruction = FindInstructionAtProgramCounter(caller, pc);
            if (!instruction || instruction->op != RdnaOpcode::SSwappcB64)
                throw std::logic_error("invalid call site");
            const auto target = request.pointer(call.userDataRegister);
            const auto at = " at program counter " + std::to_string(pc);
            if (target % 4) throw std::invalid_argument("misaligned compute call target" + at);
            if (target == request.caller()) throw std::invalid_argument("recursive compute call" + at);
            const auto entry = request.programs.find(target);
            if (entry == request.programs.end()) {
                missing = "missing_target_allocation";
                return caller;
            }
            const auto& code = entry->second;
            const auto length = UserDataCalleeLength(code, call.linkRegister);
            if (!length || *length != code.size())
                throw std::invalid_argument("incomplete or ambiguous compute return extent" + at);
            total += code.size();
            if (total > 131072) throw std::invalid_argument("linked compute program too large" + at);
            callees.push_back(code);
            sites.push_back({call, instruction->source0.reg, uint32_t(code.size() * 4), identity(code)});
        }

        words = LinkUserDataCalls(caller, calls, callees);
        DecodeRdnaProgram(words, decoded);
        // A previous invocation can clobber a later call's source. The
        // frontend proves caller-side copies but does not inspect an
        // external callee's writes until after linking.
        const auto end = caller.instructions.back().programCounter;
        for (const auto& i : decoded.instructions) {
            if (i.programCounter <= end) continue;
            if (IsDirectBranchOpcode(i.op) && i.branchTarget <= i.programCounter)
                throw std::invalid_argument("cyclic compute callee");
            if (i.op == RdnaOpcode::Invalid || i.op == RdnaOpcode::Unsupported ||
                i.op == RdnaOpcode::Unknown || !i.unsupportedReason.empty())
                throw std::invalid_argument("unsupported instruction in compute callee");
            for (const auto& site : sites) {
                const auto writes = [&](const RdnaOperand& dst, uint32_t reg) {
                    return dst.kind == RdnaOperandKind::ScalarRegister &&
                           dst.reg <= reg + 1 && reg < dst.reg + std::max(2u, i.dataDwordCount);
                };
                for (auto reg : {site.source, site.call.userDataRegister})
                    if (writes(i.destination, reg) || writes(i.destination2, reg) ||
                        i.op == RdnaOpcode::SMovreldB32 || i.op == RdnaOpcode::SMovreldB64 ||
                        i.op == RdnaOpcode::SMovrelsd2B32)
                        throw std::invalid_argument("compute callee may overwrite call source");
            }
        }
        return decoded;
    }
};
}
