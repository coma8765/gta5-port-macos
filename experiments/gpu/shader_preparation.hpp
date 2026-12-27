#pragma once

#include "gpu/submission.hpp"

#include <algorithm>
#include <array>
#include <map>

namespace ps5::gpu {
// The two adjacent LO/HI pairs include the high register flags. The
// capture is immutable for this cache's lifetime. Resource contents and
// descriptor bindings are deliberately outside the prepared prefix.
using ProgramRegisters = std::array<Word, 4>;
struct ShaderAllocation {
    const Resource& header;
    const Resource& code;
    Address entry;
    std::span<const uint8_t> instructions() const {
        return std::span(code.bytes).subspan(entry - code.address);
    }
};

inline ShaderAllocation shader_allocation(const SubmissionCapture& capture, const Resource& header,
        Address base, size_t size, Address entry, size_t offset, const char* reason) {
    const auto code = std::ranges::find(capture.resources, base, &Resource::address);
    if (code == capture.resources.end() || code->bytes.size() != size || entry < base ||
        size < 8 || entry - base > size - 8)
        throw Error{reason, offset, base, size, "resource"};
    if (std::find_if(std::next(code), capture.resources.end(),
                     [=](const Resource& r) { return r.address == base; }) != capture.resources.end())
        throw Error{"ambiguous_shader_code", offset, base, size, "resource"};
    return {header, *code, entry};
}

template<class Prefix>
class ShaderPreparation {
    std::map<ProgramRegisters, Prefix> entries;
public:
    Prefix& prepare(const ProgramRegisters& registers, auto&& resolve, auto&& compile) {
        auto it = entries.find(registers);
        if (it != entries.end()) return it->second;
        const auto vertex = resolve(0xc8, registers[0], registers[1]);
        const auto fragment = resolve(8, registers[2], registers[3]);
        return entries.emplace(registers, compile(vertex, fragment)).first->second;
    }
};
}
