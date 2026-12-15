#pragma once
#include "runtime/agc_pair.hpp"

#include <vector>

namespace ps5::runtime {
// The samplers share the same outer frame. The guest packs the
// sampler index above the owner and two other argument slots. Check
// those fields independently of the inner event and scratch stack.
struct SamplerProfile {
    struct Input {
        uint32_t slot, target, resume, sampler;
    };
    std::vector<Input> inputs{};
    unsigned copy_index{};
    uint32_t queue{}, packed_base{}, surface_return{}, parent_return{}, target{};
    uint32_t target_slot{}, state_slot{}, state{};
    uint32_t writer_return{}, reserve_return{}, acquire_return{}, sync_return{}, bind_return{}, outer_return{};
    uint32_t viewport_count{}, vertex_count{}, first_vertex{};

    bool matches(uint64_t bias, uint64_t dcb, const NestedSurface& surface, auto word,
                 unsigned index = 0, bool writer = false) const {
        const auto sp = surface.sp, owner = surface.storage;
        if (index >= inputs.size() || !sp || sp > UINT64_MAX - 0x218 || !owner || owner > UINT32_MAX ||
            !bias || bias > UINT32_MAX - packed_base || dcb != bias + queue ||
            surface.resume != bias + surface_return || surface.parent_resume != bias + parent_return ||
            surface.target != bias + target) return false;
        // Every earlier binding remains installed. The frame itself retains
        // a pointer into only the immediately preceding sampler input.
        for (unsigned i = 0; i <= index; ++i)
            if (word(owner + inputs[i].slot) != bias + inputs[i].target) return false;
        if (writer) {
            if (index != copy_index || word(sp + 0x98) != bias + inputs[index].target + 4 ||
                word(sp + 0x48) != sp + 0x88 || word(sp + 0x50) != bias + writer_return)
                return false;
        } else if (index && word(sp + 0x98) != bias + inputs[index - 1].target + 4) return false;
        const auto input = bias + inputs[index].target;
        const auto packed = uint64_t(inputs[index].sampler) << 32;
        return word(owner + target_slot) == surface.target &&
               word(owner + state_slot) == bias + state &&
               word(sp + 0x88) == sp + 0xc8 && word(sp + 0x90) == bias + (writer ? reserve_return : acquire_return) &&
               word(sp + 0xa0) == dcb && word(sp + 0xa8) == input && word(sp + 0xb8) == input &&
               word(sp + 0xc8) == sp + 0xf8 && word(sp + 0xd0) == bias + sync_return &&
               word(sp + 0xe8) == input && word(sp + 0xf8) == sp + 0x128 &&
               word(sp + 0x100) == bias + bind_return && word(sp + 0x110) == input &&
               word(sp + 0xc0) == packed && word(sp + 0xf0) == (packed | (bias + packed_base)) &&
               word(sp + 0x118) == (packed | owner) && word(sp + 0x128) == sp + 0x198 &&
               word(sp + 0x130) == bias + inputs[index].resume &&
               uint32_t(word(sp + 0x148)) == viewport_count && word(sp + 0x150) == (uint64_t(vertex_count) << 32) &&
               word(sp + 0x158) == ((uint64_t(viewport_count) << 32) | first_vertex) &&
               word(sp + 0x178) == owner && word(sp + 0x180) == owner &&
               word(sp + 0x198) == sp + 0x218 && word(sp + 0x1a0) == bias + outer_return;
    }
};
}
