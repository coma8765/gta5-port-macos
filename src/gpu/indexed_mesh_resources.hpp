#pragma once

#include "gpu/buffer_view.hpp"
#include "gpu/compiled_draw.hpp"
#include "gpu/indexed_mesh.hpp"
#include "gpu/indexed_mesh_reads.hpp"

namespace ps5::gpu {
struct IndexedMeshResources {
    std::vector<std::span<const uint8_t>> buffers;
    std::vector<Snapshot> physical;
};

// Direct indexed triangle list with a packed RG32_FLOAT vertex stream,
// four scalar Float4 views, and two indirect user pointers. Preserve raw
// (unrebased) indices for the mesh stage. Only the bounds proof adds base.
struct IndexedMeshDirect {
    std::array<std::span<const uint8_t>,6> views;
    size_t remaining{max_compiled_draw_bytes};
};

inline IndexedMeshDirect indexed_mesh_direct(const IndexedDrawStep& draw,
        std::span<const Word> merged, std::span<const Snapshot> memory) {
    const auto& p = draw.indices;
    const auto descriptor = indexed_mesh_index_descriptor(p);
    const auto base = register_value(draw.registers,0xc24a);
    if (!base || merged.size()!=32 || !std::ranges::equal(descriptor,merged.subspan(4,4)))
        throw Error{"invalid_mesh_users",p.draw_offset};
    IndexedMeshDirect out;
    auto reserve = [&](Address a, uint64_t n) {
        if (!a || !n || n>out.remaining)
            throw Error{"invalid_mesh_buffer_extent",p.draw_offset,a,n};
        check_resource_range(a,n);
        out.remaining -= n;
        return resource_range(a,n,memory);
    };
    out.views[0] = reserve(p.address,descriptor[2]);
    for (size_t i=1; i<out.views.size(); ++i) {
        const auto v = merged.subspan(4+4*i,4);
        const Address a = v[0] | (Address(v[1] & 65535)<<32);
        const Word stride = v[1] >> 16;
        if (a%4 || stride!=(i==1 ? 8u : 16u) || v[3]!=(i==1 ? 0x4022cu : 0x4dfacu))
            throw Error{"invalid_mesh_direct_descriptor",p.draw_offset};
        out.views[i] = reserve(a,uint64_t(stride)*v[2]);
    }
    for (auto i : effective_indices(out.views[0].first(p.bytes),p.width,*base))
        if (i>=merged[10]) throw Error{"invalid_mesh_index",p.draw_offset};
    return out;
}

struct IndexedMeshSelected {
    Word selector;
    std::array<Word,4> descriptor;
    std::span<const uint8_t> bytes;
};

// Repeat the bounded ISA walk on the staged inputs. A selector only
// authorizes its own V# and that V# only authorizes its entire backing.
// BDA receives the scalar words and descriptors, never a whole heap.
inline std::vector<IndexedMeshSelected> indexed_mesh_selected(std::span<const Word> instructions,
        std::span<const Word> merged, std::span<const Snapshot> memory,
        std::vector<Snapshot>& physical, size_t& remaining) {
    if (merged.size()!=32) throw Error{"invalid_mesh_users",0};
    auto pointer = [&](Word i) {
        const auto a = merged[i] | (Address(merged[i+1])<<32);
        if (!a || a%4 || a>=(Address{1}<<48)) throw Error{"invalid_mesh_pointer",0};
        return a;
    };
    const auto table = pointer(28), selectors = pointer(30);
    std::vector<IndexedMeshSelected> result;
    std::optional<BufferRange> expected;
    size_t n = 0;
    mesh_scalar_reads(instructions,merged.subspan(8),[&](Address address,size_t bytes) {
        const auto data = resource_range(address,bytes,memory);
        if (bytes>remaining) throw Error{"invalid_mesh_buffer_extent",0,address,bytes};
        remaining -= bytes;
        switch (n++ % 3) {
        case 0: {
            if (bytes!=4 || address<selectors || address-selectors>124 || result.size()>=32)
                throw Error{"invalid_mesh_selectors",0,address,bytes};
            auto& view = result.emplace_back();
            std::memcpy(&view.selector,data.data(),4);
            break;
        }
        case 1: {
            auto& view = result.back();
            if (bytes!=16 || address!=table+16*(view.selector&31u))
                throw Error{"invalid_mesh_descriptor_address",0,address,bytes};
            std::memcpy(view.descriptor.data(),data.data(),16);
            expected = mesh_vertex_range(view.descriptor,MeshReadPolicy::indexed);
            if (!expected) throw Error{"invalid_mesh_vertex_range",0,address,bytes};
            break;
        }
        default:
            if (!expected || address!=expected->address || bytes!=expected->bytes)
                throw Error{"invalid_mesh_vertex_range",0,address,bytes};
            result.back().bytes = data;
            expected.reset();
            return data;
        }
        for (const auto& r : physical) {
            if (r.address==address && r.data.size()==bytes) return data;
            if (r.address<address+bytes && address<r.address+r.data.size())
                throw Error{"overlapping_mesh_reads",0,address,bytes};
        }
        physical.push_back({address,data});
        return data;
    },MeshReadPolicy::indexed);
    if (!n || n%3) throw Error{"unsupported_mesh_reads",0};
    return result;
}

// The caller binds the exact registered instructions and authenticates the
// compiled artifact. All returned views borrow the immutable draw snapshots.
inline IndexedMeshResources indexed_mesh_resources(const CompiledModule& module,
        const IndexedDrawStep& draw, std::span<const Word> instructions,
        std::span<const Snapshot> memory) try {
    (void)indexed_mesh_plan(draw);
    const auto at = draw.indices.draw_offset;
    auto require = [at](bool ok, const char* reason) {
        if (!ok) throw Error{reason,at,0,0,"resource"};
    };
    const auto& spec = module.specialization;
    require(module.stage == CompiledStage::mesh && module.runtime_abi == 14 &&
            module.physical_addresses && module.physical_address_abi == 1 &&
            !module.runtime_image_count && module.vertex_attributes.empty() &&
            spec.size() == 2 && spec[0].id == 8237 && !spec[0].value &&
            spec[1].id == 8238 && spec[1].value == UINT32_MAX, "unsupported_mesh_abi");
    const auto lo = register_value(draw.registers,0x2cc8);
    const auto hi = register_value(draw.registers,0x2cc9);
    require(lo && hi && module.guest_entry &&
            module.guest_entry == ((Address(*hi & 255) << 40) | (Address(*lo) << 8)),
            "indexed_stage_entry_mismatch");

    require(draw.indices.automatic,"unsupported_indexed_mesh_bindings");
    // Four disabled system dwords, a direct untyped buffer and two raw
    // pointers. All four packed byte offsets are zero for direct views.
    const auto users = merged_mesh_users(draw);
    const auto& u = users.words;
    require(u.size() >= 16 && !module.push_offset && module.memory_offset_dword == 12 &&
            module.shader_data_dwords == 13 && module.shader_data_user_words.size() == 12 &&
            module.push_constants.size() == 52, "invalid_mesh_push_layout");
    for (size_t i = 0; i < 12; ++i)
        require(module.shader_data_user_words[i] == 4+i &&
                !std::memcmp(module.push_constants.data()+4*i,&u[4+i],4),
                "indexed_push_user_mismatch");
    for (size_t i = 48; i < 52; ++i)
        require(!module.push_constants[i],"unsupported_indexed_memory_offset");

    using Role = CompiledBindingRole;
    constexpr std::array<Word,4> slots{0,59,60,61};
    constexpr std::array roles{Role::guest_buffers,Role::bda_page_table,Role::fault_buffer,Role::flattened_srt};
    require(module.bindings.size() == slots.size(),"invalid_mesh_bindings");
    for (size_t i = 0; i < slots.size(); ++i) {
        const auto& b = module.bindings[i];
        require(!b.descriptor_set && b.binding == slots[i] && b.role == roles[i] &&
                b.kind == CompiledBindingKind::storage_buffer && b.count == (i ? 1u : 4u) &&
                !b.read_only && !b.image_shape && b.image_samplers.empty() &&
                b.guest_descriptor.size() == (!i ? 16u : i == 3 ? 2u : 0u),
                "invalid_mesh_bindings");
        if (i) require(b.buffer_written.empty() && b.buffer_atomic.empty() &&
                       b.buffer_extent.empty() && b.buffer_read_bound.empty(),"invalid_mesh_bindings");
    }
    const auto& storage = module.bindings[0];
    require(storage.buffer_written == std::vector<bool>(4,false) &&
            storage.buffer_atomic == std::vector<bool>(4,false),"indexed_storage_write");
    require(storage.buffer_extent == std::vector<Word>{4,32,8,8} &&
            storage.buffer_read_bound == std::vector<Word>{0,32,0,0},"invalid_mesh_extents");
    const auto& v = storage.guest_descriptor;
    require(!v[0] && !v[1] && !v[2] && !v[3] && v[4] == u[8] && v[5] == u[9] &&
            v[6] == u[10] && !v[7] && u[11] == 0x4dfac && u[9] >> 16 == 16 && u[10] == 2,
            "indexed_descriptor_mismatch");

    auto pointer = [&](size_t i) {
        const Address a = u[i] | (Address(u[i+1]) << 32);
        require(a && !(a%4) && a < (Address{1}<<48),"invalid_mesh_pointer");
        return a;
    };
    const Address direct = u[8] | (Address(u[9] & 65535) << 32);
    require(direct && !(direct%4),"invalid_mesh_pointer");
    IndexedMeshResources result;
    result.buffers.resize(4);
    result.buffers[1] = resource_range(direct,32,memory);
    const Address table = pointer(12), selectors = pointer(14);
    const auto& flat = module.bindings[3].guest_descriptor;
    // SrtPlanBuilder::Record assigns flattened slots in use order. This
    // layout consumes the high selector before the low selector. Dynamic
    // V# lookups are physical reads, not additional flattened slots.
    size_t reads = 0, budget = max_compiled_draw_bytes - 32;
    std::optional<BufferRange> expected;
    mesh_scalar_reads(instructions,std::span(u).subspan(8),[&](Address address,size_t bytes) {
        require(reads < 5,"unsupported_mesh_reads");
        const size_t n = reads++;
        const auto data = resource_range(address,bytes,memory);
        if (!n) {
            require(address == selectors && bytes == 8 &&
                    !std::memcmp(data.data(),&flat[1],4) && !std::memcmp(data.data()+4,&flat[0],4),
                    "invalid_mesh_selectors");
        } else if (n % 2) {
            const size_t slot = n / 2;
            require(address == table + (flat[slot]&31u)*16 && bytes == 16,
                    "invalid_mesh_descriptor_address");
            std::array<Word,4> raw;
            std::memcpy(raw.data(),data.data(),16);
            expected = mesh_vertex_range(raw);
            const auto base = v.data()+8+4*slot;
            // The selected V# uses the raw 0x5204 layout. The compiled
            // fetch reads two components via its typed view of that range.
            require(expected && !std::memcmp(raw.data(),base,12) && base[3] == 0x4022c,
                    "indexed_descriptor_mismatch");
        } else {
            require(expected && expected->address == address && expected->bytes == bytes &&
                    bytes <= budget,"invalid_mesh_vertex_range");
            budget -= bytes;
            result.buffers[1+n/2] = data;
            expected.reset();
            return data;
        }
        for (const auto& r : result.physical) {
            if (r.address == address && r.data.size() == bytes) return data;
            require(address+bytes <= r.address || r.address+r.data.size() <= address,
                    "overlapping_mesh_reads");
        }
        result.physical.push_back({address,data});
        return data;
    });
    require(reads == 5 && !expected,"unsupported_mesh_reads");
    return result;
} catch (Error& error) {
    error.offset = draw.indices.draw_offset;
    throw;
}
}
