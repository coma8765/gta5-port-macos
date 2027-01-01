#pragma once

#include "services/scoped_fusion.hpp"
#include "ControlFlow/GraphBuilder.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <set>
#include <string_view>

// One verified PS5S snapshot per request. The driver supplies the candidate
// fused registration and the independently bounded half resources. Never
// dereference guest addresses or use them to read outside a resource.
namespace geometry {
using Fusion = ps5::services::ScopedFusion;
using namespace ShaderRecompiler;
using Image = Fusion::Image;
using Entry = Fusion::Entry;
template<class T = uint32_t> T get(Fusion::View bytes, size_t pos) { return Fusion::get<T>(bytes,pos); }
inline void require(bool ok, const char* message) { Fusion::require(ok,message); }

struct Allocation {
    Entry entry;
    std::vector<uint32_t> words;
    uint32_t position;
};

// Check relocated sections before using the service's merge and metadata
// routines. Convert a copy to relative form for a byte-exact comparison.
inline Image relative(const Entry& entry) {
    const auto& h = entry.image;
    Image copy = h;
    Fusion::put(copy,16,uint64_t{});
    std::vector<std::pair<size_t,size_t>> ranges;
    auto section = [&](size_t field, size_t bytes, unsigned alignment) -> size_t {
        const auto address = get<uint64_t>(h,field);
        if (!address && !bytes) return 0;
        const auto start = address-entry.record.header;
        require(start >= 96 && start <= h.size() && !(start%alignment) && bytes <= h.size()-start,
                "invalid geometry section extent");
        if (bytes) {
            for (auto [lo,hi] : ranges)
                require(start >= hi || start+bytes <= lo, "overlapping geometry sections");
            ranges.emplace_back(start,start+bytes);
        }
        Fusion::put(copy,field,uint64_t(start-field));
        return start;
    };
    const auto user = section(8, get<uint64_t>(h,8) ? 56 : 0, 8);
    section(24,8u*h[91],4);
    section(32,8u*h[92],4);
    section(40,get<uint16_t>(h,88),4);
    section(48,4ull*get(h,80),4);
    section(56,4u*get<uint16_t>(h,86),4);
    if (user)
        for (unsigned i=0; i<5; ++i)
            section(user+8*i,2u*get<uint16_t>(h,user+44+2*i),2);
    return copy;
}

inline uint32_t stages(const Entry& e) {
    require(get<uint16_t>(e.image,88) >= 16, "missing geometry stage metadata");
    return get(Fusion::section(e,40,16),12);
}

inline void require_registers(const Entry& entry) {
    const auto sh = Fusion::registers(entry);
    std::set<uint32_t> seen;
    for (size_t i=0; i<sh.size(); i+=8) {
        auto reg = get(sh,i);
        if ((reg >= 0x88 && reg <= 0x8b) || reg == 0xc8 || reg == 0xc9)
            require(seen.insert(reg).second, "ambiguous geometry register");
    }
    require(seen.contains(0x8a), "missing GS RSRC1 (0x8a)");
    require(seen.contains(0x8b), "missing GS RSRC2 (0x8b, USER_SGPR)");
    if (entry.record.type != 4) {
        require(seen.contains(0x88) && seen.contains(0x89), "missing GS back entry (0x88/0x89)");
        require(seen.contains(0xc8) && seen.contains(0xc9), "missing ES entry (0xc8/0xc9)");
    }
}

inline uint32_t resource(const Entry& entry, uint32_t reg) {
    const auto sh = Fusion::registers(entry);
    return get(sh,Fusion::reg(sh,reg));
}

inline uint32_t users(uint32_t r2) {
    return ((r2>>1)&31) | ((r2>>22)&32);
}

inline void check_resources(const Entry& result, const Image& merged) {
    const auto r2 = resource(result,0x8b);
    const auto expected = get(merged,Fusion::reg(merged,0x8b));
    require(users(r2) == users(expected), "fused metadata mismatch in RSRC2 USER_SGPR count");
    require(r2 == expected, "fused metadata mismatch in RSRC2");
    require(resource(result,0x8a) == get(merged,Fusion::reg(merged,0x8a)),
            "fused metadata mismatch in RSRC1");
}

// The fused registration inherits the back user-data table, independently
// of the front USER_SGPR field used for translation.
inline void check_user_data(const Entry& back, const Entry& result) {
    const bool present = get<uint64_t>(back.image,8) != 0;
    require(present == bool(get<uint64_t>(result.image,8)), "fused user_data presence mismatch");
    if (!present) return;
    const auto source = Fusion::section(back,8,56);
    const auto fused = Fusion::section(result,8,56);
    constexpr const char* errors[] = {
        "fused eud_size_dw mismatch", "fused srt_size_dw mismatch",
        "fused direct_resource_count mismatch", "fused sharp_resource_count[0] mismatch",
        "fused sharp_resource_count[1] mismatch", "fused sharp_resource_count[2] mismatch",
        "fused sharp_resource_count[3] mismatch"
    };
    size_t field = 40;
    for (auto error : errors) {
        require(get<uint16_t>(source,field) == get<uint16_t>(fused,field), error);
        field += 2;
    }
}

inline uint64_t program(const Entry& entry, uint32_t lo) {
    const auto sh = Fusion::registers(entry);
    auto low = Fusion::reg(sh,lo), high = Fusion::reg(sh,lo+1);
    require(high == low+8, "invalid geometry program pair");
    return (uint64_t(get(sh,low))<<8) | (uint64_t(get(sh,high)&255)<<40);
}

inline RdnaProgram decode_handoff(std::span<const uint32_t> words, size_t extent) {
    require(extent && !(extent%4) && extent <= words.size_bytes(), "invalid front executable extent");
    size_t end = extent/4;
    while (end && words[end-1] == 0xbf9f0000) --end;
    require(end > 1 && (words[end-1] == 0xbefd2106 || words[end-1] == 0xbe802006),
            "missing S6 handoff");
    // A literal can look like the terminal transfer. Decode from PC zero.
    auto decoded = DecodeRdnaFrontProgram(words.first(end));
    require(decoded.code.size() == end, "mismatched S6 handoff");
    auto clobbers = [](const RdnaOperand& dst, unsigned width) {
        return dst.kind == RdnaOperandKind::ScalarRegister && dst.reg < 8 && dst.reg+width > 6;
    };
    for (const auto& i : decoded.instructions) {
        require(!clobbers(i.destination,i.dataDwordCount) && !clobbers(i.destination2,2),
                "overwritten S6 handoff");
        require(i.op != RdnaOpcode::SCodeEnd && i.op != RdnaOpcode::SSwappcB64 &&
                i.op != RdnaOpcode::SCallB64 && i.op != RdnaOpcode::SRfeB64 &&
                (!IsDirectBranchOpcode(i.op) || i.branchTarget <= (end-1)*4),
                "unsupported front control flow");
    }
    return decoded;
}

inline size_t handoff(const Allocation& front) {
    const auto& words = front.words;
    require(!get(front.entry.image,72), "unsupported front constants");
    std::string_view bytes(reinterpret_cast<const char*>(words.data()),words.size()*4);
    auto trailer = bytes.size() < 24 ? bytes.npos : bytes.rfind("barefoot",bytes.size()-24);
    require(trailer != bytes.npos, "missing front trailer");
    uint32_t extent;
    std::memcpy(&extent,bytes.data()+trailer+20,4);
    require(extent && !(extent%4) && extent <= trailer, "invalid front executable extent");
    return decode_handoff(words,extent).code.size()-1;
}

inline size_t control_flow(std::span<const uint32_t> words, size_t offset) {
    RdnaProgram decoded;
    DecodeRdnaProgram(words,decoded);
    require(FindInstructionAtProgramCounter(decoded,offset) &&
            decoded.instructions.back().op == RdnaOpcode::SEndpgm, "missing linked back program");
    for (const auto& i : decoded.instructions)
        if (i.programCounter >= offset && (IsDirectBranchOpcode(i.op) || i.op == RdnaOpcode::SCallB64))
            require(i.branchTarget >= offset, "branch escapes back program");
    const auto cfg = GraphBuilder{}.Build(decoded);
    require(!cfg.unsupported && cfg.FindBlock(cfg.entryBlock).startProgramCounter == 0,
            "unsupported linked control flow");
    std::vector<uint32_t> pending{cfg.entryBlock};
    std::set<uint32_t> visited;
    while (!pending.empty()) {
        auto id = pending.back();
        pending.pop_back();
        if (!visited.insert(id).second) continue;
        const auto& block = cfg.FindBlock(id);
        if (block.startProgramCounter <= offset && offset < block.endProgramCounter)
            return cfg.blocks.size();
        pending.insert(pending.end(), block.successors.begin(), block.successors.end());
    }
    throw std::runtime_error("unreachable linked back entry");
}

}
