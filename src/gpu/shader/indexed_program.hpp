#pragma once

#include "gpu/buffer_view.hpp"
#include "gpu/indexed_queue.hpp"
#include "gpu/shader/program_sections.hpp"
#include <algorithm>

namespace ps5::gpu {
enum class IndexedProgramStage : uint8_t { compute = 0, pixel = 1, primitive = 2 };

// Borrowed views into exact snapshots. The caller authenticates the live
// registration and decodes the ISA before using the program for execution.
struct IndexedProgram {
    IndexedProgramStage stage;
    Address header_address, code_address, entry;
    std::span<const uint8_t> header, code;
    std::span<const uint8_t> instructions() const { return code.subspan(entry - code_address); }
};

inline Word indexed_program_register(IndexedProgramStage stage) {
    switch (stage) {
    case IndexedProgramStage::compute: return 0x20c;
    case IndexedProgramStage::pixel: return 8;
    case IndexedProgramStage::primitive: return 0xc8;
    }
    throw Error{"invalid_indexed_program_stage", 0};
}

inline IndexedProgram bind_indexed_program(std::span<const Resource> resources, IndexedProgramStage stage,
                                            Word low, Word high, size_t offset = 0) {
    const auto reg = indexed_program_register(stage);
    const Address entry = (Address(high & 255) << 40) | (Address(low) << 8);
    auto require = [&](bool valid) {
        if (!valid) throw Error{"invalid_indexed_program", offset, entry, 0, "resource"};
    };
    require(entry != 0);
    std::optional<IndexedProgram> found;
    for (const auto& r : resources) {
        const auto size = r.bytes.size();
        auto read = [&](size_t at, unsigned n) { return program_detail::read_field(r, at, n); };
        if (size < 96 || r.bytes[90] != uint8_t(stage) ||
            read(0,4) != 0x34333231 || read(4,4) != 0x18) continue;
        const auto base = read(16,8);
        const auto length = read(68,4);
        if (entry < base || entry - base >= length) continue;
        require(!found && r.address && !(r.address % 8) && size <= 65536 &&
                read(64,4) == size && base && !(base % 256) && !(length % 4));
        check_resource_range(r.address, size);
        check_resource_range(base, length);
        require(program_detail::relocated_program(r, reg, low, high, program_detail::Sections::indexed));
        require(base + length <= r.address || r.address + size <= base);
        // An exact snapshot accompanied by a partial alias is ambiguous.
        std::span<const uint8_t> code;
        for (const auto& other : resources) {
            if (&other == &r || other.bytes.empty()) continue;
            auto overlaps = [&](Address start, Address bytes) {
                return other.address >= start ? other.address - start < bytes :
                                                start - other.address < other.bytes.size();
            };
            require(!overlaps(r.address, size));
            if (!overlaps(base, length)) continue;
            require(code.empty() && other.address == base && other.bytes.size() == length);
            code = other.bytes;
        }
        require(!code.empty());
        found = IndexedProgram{stage, r.address, base, entry, r.bytes, code};
    }
    require(found.has_value());
    return *found;
}

namespace program_detail {
inline IndexedProgram from_registers(std::span<const Resource> resources, IndexedProgramStage stage,
                                     const std::shared_ptr<const RegisterFile>& registers, size_t offset) {
    const auto reg = 0x2c00 + indexed_program_register(stage);
    const auto low = register_value(registers, reg), high = register_value(registers, reg + 1);
    if (!low || !high) throw Error{"missing_indexed_program_register", offset, 0, 0, "resource"};
    const auto bound = bind_indexed_program(resources, stage, *low, *high, offset);
    if (stage == IndexedProgramStage::primitive) {
        // The export tool and Metal consumer also read standalone captures.
        // A second relocated GS entry in this same allocation belongs to
        // the same draw. Its presence alone does not select a shader stage.
        const auto& header = *std::ranges::find_if(resources,[&](const Resource& r) {
            return r.bytes.data() == bound.header.data() && r.bytes.size() == bound.header.size();
        });
        const auto sh = read_field(header,32,8) - header.address;
        const auto count = header.bytes[92]; // sections already validated
        for (size_t i=0; i+1<count; ++i) {
            const auto pos = sh+8*i;
            if (read_field(header,pos,4) != 0x88 || read_field(header,pos+8,4) != 0x89) continue;
            const auto address = (read_field(header,pos+4,4)<<8) | (read_field(header,pos+12,1)<<40);
            if (address < bound.code_address || address-bound.code_address >= bound.code.size()) continue;
            const auto gs = register_value(registers,0x2c88);
            const auto gs_hi = register_value(registers,0x2c89);
            if (!gs || !gs_hi || !relocated_program(header,0x88,*gs,*gs_hi,Sections::indexed))
                throw Error{"invalid_fused_program_pair",offset,address,0,"resource"};
            break;
        }
    }
    return bound;
}
}

inline IndexedProgram bind_indexed_program(std::span<const Resource> resources,
                                           const IndexedDrawStep& draw, IndexedProgramStage stage) {
    if (stage == IndexedProgramStage::compute)
        throw Error{"invalid_indexed_program_stage", draw.indices.draw_offset};
    return program_detail::from_registers(resources, stage, draw.registers, draw.indices.draw_offset);
}

inline IndexedProgram bind_indexed_program(std::span<const Resource> resources, const GridStep& grid) {
    return program_detail::from_registers(resources, IndexedProgramStage::compute, grid.registers, grid.offset);
}
}
