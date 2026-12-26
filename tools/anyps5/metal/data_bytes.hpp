#pragma once
#include "spirv.hpp"

#include <algorithm>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace bridge {
inline void require_binding(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}

// Pinned registration modules access shader_data without OpArrayLength.
// Accept only direct constant word loads. Audit all uses of each resulting
// pointer, rejecting aliases, stores, atomics and dynamic offsets. The words
// must be the original, validated module used to construct this compiler.
inline size_t data_bytes(std::span<const uint32_t> words, uint32_t root) {
    require_binding(words.size() >= 5 && words[0] == 0x07230203 && root && root < words[3],
                    "missing shader_data module");
    auto visit = [&](auto inspect) {
        for (size_t pos = 5; pos < words.size();) {
            const unsigned count = words[pos] >> 16;
            require_binding(count && count <= words.size()-pos, "invalid instruction size");
            inspect(spv::Op(words[pos] & 65535), words.subspan(pos+1,count-1));
            pos += count;
        }
    };
    std::unordered_set<uint32_t> types, pointers;
    bool loaded = false;
    std::unordered_map<uint32_t,uint32_t> constants;
    size_t bytes = 0;
    bool declared = false;
    visit([&](spv::Op op, auto x) {
        if (op == spv::OpTypeInt && x.size() == 3 && x[1] == 32 && x[2] == 0)
            types.insert(x[0]);
        if (op == spv::OpConstant && x.size() == 3 && types.contains(x[0]))
            constants.emplace(x[1],x[2]);
        if (op == spv::OpVariable && x.size() == 3 && x[1] == root && x[2] == spv::StorageClassStorageBuffer)
            declared = true;
        if (op != spv::OpAccessChain || x.size() < 3 || x[2] != root) return;
        require_binding(x.size() == 5 && constants.contains(x[3]) && constants.at(x[3]) == 0 &&
                        constants.contains(x[4]) && constants.at(x[4]) < UINT32_MAX/4,
                        "nonconstant shader_data index");
        bytes = std::max(bytes, (size_t(constants.at(x[4]))+1)*4);
        pointers.insert(x[1]);
    });
    require_binding(declared && bytes, "missing shader_data loads");
    visit([&](spv::Op op, auto x) {
        if (op == spv::OpName || op == spv::OpDecorate || op == spv::OpConstant) return;
        for (unsigned j = 0; j < x.size(); ++j) {
            // Operand positions are zero-based after the instruction header.
            // Literal capability, scalar width, extended opcode and image
            // operands mask can equal an ID. Still inspect all ID operands.
            if ((op == spv::OpEntryPoint && j == 0) ||
                (op == spv::OpTypeVector && j == 2) ||
                (op == spv::OpCapability && j == 0) ||
                ((op == spv::OpTypeInt || op == spv::OpTypeFloat) && j == 1) ||
                (op == spv::OpExecutionMode && j >= 1) ||
                (op == spv::OpExtInst && j == 3) ||
                (op == spv::OpImageFetch && j == 4)) continue;
            if (x[j] == root) {
                require_binding((op == spv::OpVariable && j == 1) ||
                                (op == spv::OpAccessChain && j == 2),
                                "unexpected shader_data use");
            } else if (pointers.contains(x[j])) {
                if (op == spv::OpAccessChain && j == 1) continue;
                require_binding(op == spv::OpLoad && x.size() == 3 && j == 2 && types.contains(x[0]),
                                "unexpected shader_data pointer use");
                loaded = true;
            }
        }
    });
    // Dead access chains still contribute to the conservative byte bound.
    // Every actual pointer use above must be a plain word load.
    require_binding(loaded, "unused shader_data block");
    return bytes;
}
}
