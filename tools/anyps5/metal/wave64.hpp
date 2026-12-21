#pragma once
#include "bridge_bindings.hpp"
#include <sstream>
#include <string_view>
#include <regex>
#include <set>

namespace bridge {
// Limited to the pinned Cross vertex-for-tessellation ABI. All lanes must
// reach every barrier. Reject unproven control flow and calls inside helpers.
inline std::string wave64_source(std::string source, std::span<const uint32_t> words) {
    unsigned shuffles = 0, finds = 0, votes = 0, broadcasts = 0, elections = 0;
    for (size_t i = 5; i < words.size();) {
        const auto n = words[i] >> 16;
        require_binding(n && n <= words.size()-i, "bad instruction");
        const auto op = spv::Op(words[i]&65535);
        if (op == spv::OpMemoryModel)
            require_binding(n == 3 && words[i+1] == spv::AddressingModelLogical, "physical addressing");
        require_binding(op != spv::OpGroupNonUniformRotateKHR && op != spv::OpGroupNonUniformQuadAllKHR &&
                        op != spv::OpGroupNonUniformQuadAnyKHR && op != spv::OpGroupNonUniformPartitionNV,
                        "unsupported subgroup extension");
        if (op == spv::OpMemberDecorate && n >= 5 && words[i+3] == spv::DecorationBuiltIn)
            require_binding(words[i+4] < spv::BuiltInSubgroupSize, "unsupported member builtin");
        if (op == spv::OpGroupNonUniformBallot) ++votes;
        else if (op == spv::OpGroupNonUniformBroadcastFirst) ++broadcasts;
        else if (op == spv::OpGroupNonUniformShuffle) ++shuffles;
        else if (op == spv::OpGroupNonUniformBallotFindLSB) ++finds;
        else if (op == spv::OpGroupNonUniformElect) ++elections;
        else require_binding(op < spv::OpGroupNonUniformElect || op > spv::OpGroupNonUniformQuadSwap,
                             "unsupported subgroup operation");
        if (op == spv::OpDecorate && n >= 4 && words[i+2] == spv::DecorationBuiltIn)
            require_binding(words[i+3] < spv::BuiltInSubgroupSize || words[i+3] > spv::BuiltInSubgroupLtMask ||
                            words[i+3] == spv::BuiltInSubgroupLocalInvocationId ||
                            (words[i+3] >= spv::BuiltInVertexIndex && words[i+3] <= spv::BuiltInInstanceIndex),
                            "unsupported wave builtin");
        i += n;
    }
    const auto entry = source.find("kernel void archive_main(");
    require_binding(entry != std::string::npos, "missing kernel");
    const std::string lane = "[[thread_index_in_simdgroup]]";
    const auto at = source.find(lane,entry);
    if (at != std::string::npos)
        source.replace(at,lane.size(),"[[thread_index_in_threadgroup]], uint wavePart [[simdgroup_index_in_threadgroup]]");
    require_binding(!shuffles || (votes && finds), "shuffle without ballot");
    if (!votes && !broadcasts && !elections && !finds) return source;
    require_binding(at != std::string::npos, "missing lane id");
    const std::string call = "spvSubgroupBallot(";
    const auto def = source.find(call);
    require_binding(!votes || (def < entry && source.find(call,def+call.size()) > entry), "ballot in helper");
    std::string prefix = source.substr(0,entry);
    // Each SIMD group reduces logical lane bits independently. The mapping
    // of logical lanes to hardware SIMD groups need not be consecutive.
    prefix += R"(
inline uint waveRead(threadgroup uint* data, uint lane, uint value, uint index) {
    data[lane] = value;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    uint result = data[index];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    return result;
}
inline uint2 waveFirst(threadgroup uint2* parts, uint lane, uint2 value) {
    if (!lane) parts[0] = value;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    uint2 result = parts[0];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    return result;
}
inline uint4 waveVote(threadgroup uint2* parts, uint part, uint lane, bool yes) {
    uint bit = uint(yes) << (lane & 31u);
    uint2 bits = simd_or(lane < 32u ? uint2(bit,0u) : uint2(0u,bit));
    if (simd_is_first()) parts[part] = bits;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    uint2 result = parts[0] | parts[1];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    return uint4(result,0u,0u);
}
)";
    std::istringstream body(source.substr(entry));
    unsigned depth = 0, seen = 0;
    bool guard = false;
    // Nested barriers are only safe under a wave-uniform branch. Recognize
    // a reduction on both halves of a previous, unmodified SSA ballot.
    std::set<std::string> masks;
    static const std::regex vote(R"(    uint4 (_[0-9]+) = spvSubgroupBallot\(.*\);)");
    static const std::regex branch(R"(    if \(!\(\((_[0-9]+)\.x \| \1\.y\) != 0u\)\))");
    // Indexed gather loop. All lanes remain converged through its one
    // exit, controlled by OR of the two halves of the pending lane mask.
    static const std::regex tail(
        R"(        uint4 (_[0-9]+) = spvSubgroupBallot\(_[0-9]+\);\n)"
        R"(        (_[0-9]+) = \1\.x;\n        (_[0-9]+) = \1\.y;\n)"
        R"(        uint (_[0-9]+) = \2 \| \3;\n)"
        R"((?:        (?:uint |bool )?_[0-9]+ = [^;\n]+;\n)*        if \(\4 != 0u\)\n        \{\n)"
        R"((?:            _[0-9]+ = (?:_[0-9]+|true);\n)*            continue;\n        \}\n)"
        R"(        else\n        \{\n            break;\n        \}\n    \})");
    // Check that the source is a first set bit, or zero for an empty vote.
    static const std::regex selection(
        R"(        uint4 (_[0-9]+) = spvSubgroupBallot\(_[0-9]+\);\n)"
        R"(        uint (_[0-9]+) = \1\.x;\n        uint (_[0-9]+) = \1\.y;\n)"
        R"(        uint (_[0-9]+) = \2 \| \3;\n        bool (_[0-9]+) = \4 != 0u;\n)"
        R"(        uint (_[0-9]+) = spvSubgroupBallotFindLSB\(\1, gl_SubgroupSize\);\n)"
        R"(        uint (_[0-9]+) = \5 \? \6 : 0u;\n)"
        R"(        uint _[0-9]+ = spvSubgroupShuffle\(_[0-9]+, \7\);)");
    bool uniform = false, gather = false, canElse = false;
    if (shuffles) {
        const auto loop = source.find("    for (;;)\n",entry);
        std::smatch end;
        require_binding(loop != std::string::npos &&
                        source.find("    for (;;)\n",loop+1) == std::string::npos &&
                        std::regex_search(source.cbegin()+loop,source.cend(),end,tail),
                        "unsupported gather loop");
        const auto pre = source.substr(loop,end.position());
        require_binding(shuffles == 1 && std::regex_search(pre,selection), "unverified gather source");
        require_binding(pre.find("break;")==std::string::npos && pre.find("continue;")==std::string::npos &&
                        pre.find("if (")==std::string::npos, "divergent gather");
    }
    const std::string first = "spvSubgroupBroadcastFirst(", elect = "simd_is_first()";
    for (std::string line; std::getline(body,line);) {
        if (line.find("return") != std::string::npos)
            require_binding(guard && line == "        return;", "early return in wave");
        guard = line == "    if (any(gl_GlobalInvocationID >= spvStageInputSize))";
        std::smatch match;
        // The only accepted nested blocks belong to this if/else or to
        // the checked loop. Do not carry a proof to the next statement.
        if (depth == 1 && line != "    {") {
            uniform = (canElse && line == "    else") ||
                      (std::regex_match(line,match,branch) && masks.contains(match[1].str()));
            gather = shuffles && line == "    for (;;)";
        }
        canElse = depth == 2 && uniform && line == "    }";
        if (std::regex_match(line,match,vote)) masks.insert(match[1].str());
        if (const auto pos = line.find(first); pos != std::string::npos) {
            require_binding(depth == 1 && line.starts_with("    uint2 ") && broadcasts &&
                            line.substr(0,pos).find_first_of("?{}&|") == std::string::npos, "nonuniform broadcast");
            line.replace(pos,first.size(),"waveFirst(waveParts, gl_SubgroupInvocationID, ");
            --broadcasts;
        }
        if (const auto pos = line.find(elect); pos != std::string::npos) {
            require_binding(depth == 1 && line.starts_with("    bool ") && elections,
                            "nonuniform election");
            line.replace(pos,elect.size(),"(gl_SubgroupInvocationID == 0u)");
            --elections;
        }
        if (line.find("spvSubgroupBallotFindLSB(") != std::string::npos) {
            const auto size = line.find(", gl_SubgroupSize)");
            require_binding(finds && size != std::string::npos, "unexpected ballot search");
            --finds;
            line.replace(size,std::string_view(", gl_SubgroupSize)").size(),", 64u)");
        }
        const std::string read = "spvSubgroupShuffle(";
        if (const auto pos = line.find(read); pos != std::string::npos) {
            require_binding(shuffles && gather && depth==2 && line.starts_with("        uint ") &&
                            line.find_first_of("?{}")==std::string::npos, "unsupported gather");
            --shuffles;
            line.replace(pos,read.size(),"waveRead(waveData, gl_SubgroupInvocationID, ");
        }
        if (const auto pos = line.find(call); pos != std::string::npos) {
            require_binding(((depth == 1 && line.starts_with("    ") && line[4] != ' ') ||
                             (depth == 2 && (uniform || gather) && line.starts_with("        uint4 "))) &&
                            line.substr(0,pos).find_first_of("?{}&|") == std::string::npos &&
                            line.find(call,pos+1) == std::string::npos, "nonuniform ballot");
            line.replace(pos,call.size(),"waveVote(waveParts, wavePart, gl_SubgroupInvocationID, ");
            ++seen;
        }
        prefix += line + "\n";
        if (line == "{") prefix += "    threadgroup uint2 waveParts[2];\n    threadgroup uint waveData[64];\n";
        depth += std::count(line.begin(),line.end(),'{');
        depth -= std::count(line.begin(),line.end(),'}');
    }
    require_binding(seen == votes && !depth && !broadcasts && !elections && !finds && !shuffles, "unmatched ballot");
    return prefix;
}
}
