#pragma once
#include "geometry.hpp"

namespace geometry {
// The caller owns the full allocation underlying the returned program.
inline RdnaProgram original_front(Fusion::View record, std::span<const uint32_t> words,
                                  size_t& extent) {
    const size_t size = get(record,64);
    require(size >= 96 && size <= 65536 && size <= record.size(), "invalid front header size");
    const auto h = record.first(size);
    const auto bytes = record.subspan(size);
    require(bytes.size() == words.size_bytes() &&
            !std::memcmp(bytes.data(), words.data(), bytes.size()), "front allocation mismatch");
    require(!(h.size()%8) && get(h,0) == 0x34333231 && get(h,4) == 24 &&
            h[90] == 4 && !get<uint64_t>(h,16) && !get(h,72) &&
            get(h,68) == bytes.size(), "invalid relative front header or allocation length");
    const auto relative = get<uint64_t>(h,32);
    require(relative >= 64 && !(relative%4) && h[92] >= 2 &&
            relative <= h.size()-32 && 8u*h[92] <= h.size()-32-relative &&
            get(h,32+relative) == 0x8a && get(h,40+relative) == 0x8b, "invalid front registers");

    for (unsigned i=2; i<h[92]; ++i) {
        const auto reg = get(h,32+relative+8*i);
        require(reg != 0x8a && reg != 0x8b, "ambiguous front registers");
    }

    // Only the single-section layout with a fixed final trailer is supported.
    // Check both aligned ranges before decoding. A marker search or a decode
    // exception alone cannot establish where the executable ends.
    const std::string_view raw(reinterpret_cast<const char*>(bytes.data()),bytes.size());
    require(raw.size() >= 64 && !(raw.size()%16), "invalid allocation size");
    const size_t trailer = raw.size()-48;
    require(raw.substr(trailer,8) == "barefoot" &&
            raw.find("barefoot") == trailer && raw.rfind("barefoot") == trailer &&
            get(bytes,trailer+16) == 1 && !get(bytes,trailer+24) && !get<uint64_t>(bytes,trailer+40),
            "unsupported or ambiguous front trailer");
    extent = get(bytes,trailer+20);
    const size_t section = (extent+15) & ~size_t{15};
    const size_t length = get(bytes,trailer+28);
    require(extent && !(extent%4) && section < trailer && length >= 8 &&
            length <= trailer-section && trailer-section-length < 16 &&
            raw.substr(section,4) == "sl00" && get(bytes,section+4) && get(bytes,section+4) <= length-8 &&
            raw.substr(extent,section-extent).find_first_not_of('\0') == raw.npos &&
            raw.substr(section+length,trailer-section-length).find_first_not_of('\0') == raw.npos,
            "invalid executable extent, section or padding");

    auto decoded = decode_handoff(words,extent);
    const size_t transfer = decoded.code.size()-1;
    for (const auto& i : decoded.instructions) {
        require(i.op != RdnaOpcode::Invalid && i.op != RdnaOpcode::Unknown &&
                i.op != RdnaOpcode::Unsupported && i.unsupportedReason.empty(),
                "unsupported front instruction");
        require(!IsDirectBranchOpcode(i.op) || FindInstructionAtProgramCounter(decoded,i.branchTarget),
                "invalid front branch target");
    }
    std::vector<uint32_t> pending{0};
    std::vector<bool> seen(transfer+1);
    while (!pending.empty()) {
        const auto pc = pending.back();
        pending.pop_back();
        const auto* i = FindInstructionAtProgramCounter(decoded,pc);
        require(i, "invalid front instruction boundary");
        if (seen[pc/4]) continue;
        seen[pc/4] = true;
        if (IsDirectBranchOpcode(i->op)) pending.push_back(i->branchTarget);
        if (i->op != RdnaOpcode::SBranch && i->op != RdnaOpcode::SSetpcB64)
            pending.push_back(pc+4*i->wordCount);
    }
    require(seen.back(), "unreachable S6 handoff");
    return decoded;
}
}
