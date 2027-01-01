#pragma once

#include "scoped_child_draw.hpp"
#include "scoped_empty_fetch.hpp"
#include "scoped_resources.hpp"

namespace ps5::runtime::live_profile::scoped_detail {
// GFX10 straight-line, register-only primitive. Allocation and two exports
// feed the disabled raster pass. Decode every reachable instruction including
// extension words. Never infer purity from a missing descriptor list.
inline bool export_only_primitive(std::span<const uint8_t> bytes) {
    using W = uint32_t;
    if (bytes.empty() || bytes.size() > 4096 || bytes.size()%4) return false;
    auto next = [&] {
        W word;
        std::memcpy(&word,bytes.data(),4);
        bytes = bytes.subspan(4);
        return word;
    };
    bool allocated = false, primitive = false, position = false;
    while (!bytes.empty()) {
        const auto w = next();
        if (w == 0xbf810000) return position; // END, remaining allocation is unreachable
        if (position) return false;
        if ((w & 0xfffffff0) == 0xbfa00000 || w == 0xbf800000 || w == 0xbf8cff0f)
            continue; // prefetch, NOP, export wait
        if (w == 0xbf900009 && !allocated) {
            allocated = true;
            continue;
        }
        if (w == 0xf8000941 && allocated && !primitive && !bytes.empty()) {
            if (next()) return false;
            primitive = true;
            continue;
        }
        if (w == 0xf80008cf && primitive && !bytes.empty()) {
            next();
            position = true;
            continue;
        }
        const W scalar = w & 0xff800000;
        if (scalar == 0x81800000 || scalar == 0x87000000 || scalar == 0x88000000 ||
            scalar == 0x8f000000 || scalar == 0x90800000 || scalar == 0x93800000) {
            // SUB, AND, OR, shifts and BFE. Limit writes to ordinary
            // SGPRs and the mask and allocation registers.
            const W dst = (w >> 16) & 127;
            if (dst > 107 && dst != 124 && dst != 126) return false;
            if (scalar == 0x90800000 && dst != 126) return false;
            // One optional literal dword.
            if ((w & 255) == 255 || ((w >> 8) & 255) == 255) {
                if (bytes.empty()) return false;
                next();
            }
            continue;
        }
        // Compact vector AND, logical shift, MOV and CVT_F32_U32.
        // Exclude SDWA, DPP and literal extensions.
        const W vector = w & 0xfe000000;
        const W unary = w & 0xfe01fe00;
        auto source = [](W operand) { return operand < 249 || operand >= 256; };
        if (vector == 0x36000000 || vector == 0x2c000000 ||
            unary == 0x7e000200 || unary == 0x7e000c00) {
            if (!source(w & 511)) return false;
            continue;
        }
        if ((w >> 16) == 0xd541 && !bytes.empty()) { // V_MAD_F32
            const W fields = next();
            for (unsigned shift : {0u,9u,18u})
                if (!source((fields >> shift) & 511)) return false;
            continue;
        }
        return false;
    }
    return false;
}

// Only for a taken independent call. All active stage inputs must be
// established inside the child. The result is a delta, never a replacement
// for the full parent register banks. CX is restored on return.
inline ScopedChildState indexed_child(const gpu::SubmissionCapture& capture, ScopedPredicatedJump jump,
                                       const IndexedLiveInventory* inventory = nullptr) {
    using Source = IndexedOperand::Source;
    using namespace gpu::program_detail;
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("unsupported_scoped_child_draw");
    };
    // Enable, call and disable are validated by scoped_predicated_jump.
    // Require one exact immutable predicate even for standalone reduction.
    const auto pred = std::ranges::find(capture.resources,jump.predicate,&gpu::Resource::address);
    require(pred != capture.resources.end() && pred->bytes.size() == 8 &&
            std::ranges::any_of(pred->bytes,[](auto b) { return b != 0; }));
    auto exact = [&](uint64_t address,size_t bytes,Source role) {
        if (inventory) require(inventory->operands().contains({address,bytes,role}));
    };
    exact(jump.predicate,8,Source::mapping);
    auto observe = [&](uint64_t address,size_t bytes,bool table) {
        exact(address,bytes,table ? Source::register_table : Source::mapping);
    };
    auto primitive = [&](const auto& sh) {
        require(sh.contains(0xc8) && sh.contains(0xc9) && sh.contains(0x8a) && sh.contains(0x8b));
        const auto low = sh.at(0xc8), high = sh.at(0xc9);
        const auto entry = (uint64_t(high) << 40) | (uint64_t(low) << 8);
        require(high < 256 && entry);
        const auto code = std::ranges::find(capture.resources,entry,&gpu::Resource::address);
        require(code != capture.resources.end());
        bool found = false;
        for (const auto& r : capture.resources) {
            if (r.bytes.size() < 96 || r.bytes[90] != 2 || read_field(r,0,4) != 0x34333231 ||
                read_field(r,4,4) != 0x18 || read_field(r,16,8) != entry) continue;
            require(!found && read_field(r,64,4) == r.bytes.size() && read_field(r,68,4) == code->bytes.size());
            const auto controls = resource_detail::empty_primitive_fetch(r,low,high);
            require(controls && controls->at(0) == sh.at(0x8a) && controls->at(1) == sh.at(0x8b));
            exact(r.address,r.bytes.size(),Source::shader_header);
            found = true;
        }
        exact(entry,code->bytes.size(),Source::shader_code);
        require(found && export_only_primitive(code->bytes));
    };
    return reduce_child<true>(capture,jump,ScopedChildState{.instances=0},observe,primitive);
}
}
