#pragma once

#include "gpu/indexed_compute_buffers.hpp"
#include "gpu/scoped_storage_array.hpp"
#include "gpu/scoped_volume_layout.hpp"

namespace ps5::gpu {
struct IndexedComputeImage {
    BufferRange range;
    std::span<const uint8_t> bytes;
    Word width, height, depth, texel_bytes;
    bool volume;

    size_t offset(Word x, Word y, Word z) const {
        if (volume)
            return ScopedVolumeLayout{range.address,range.bytes,width,height,depth}.offset(x,y,z);
        return ScopedStorageArray{range.address,range.bytes,width,height,depth,texel_bytes}.offset(x,y,z);
    }
};

// The caller resolves the buffer bindings for this grid and authenticates
// the compiled shader. A reflected T# must independently match the complete
// registered direct RW slot. The returned view borrows the acquired version.
inline IndexedComputeImage resolve_indexed_compute_image(
        const SubmissionCapture& capture, const GridStep& grid, std::span<const Snapshot> current,
        const IndexedComputeBuffers& buffers, std::array<Word,8> descriptor) {
    auto require = [&](bool ok, const char* reason) {
        if (!ok) throw Error{reason,grid.offset,0,0,"resource"};
    };
    const auto program = bind_indexed_program(capture.resources,grid);
    auto unchanged = [&](Address address, std::span<const uint8_t> bytes) {
        require(std::ranges::equal(bytes,resource_range(address,bytes.size(),current)),
                "changed_indexed_shader");
    };
    unchanged(program.header_address,program.header);
    unchanged(program.code_address,program.code);
    const auto layout = indexed_compute_layout(program.header_address,program.header);
    require(layout && !layout->words && layout->direct_rw_images.size() == 1,
            "invalid_indexed_compute_image_layout");
    const auto rsrc = register_value(grid.registers,0x2e13);
    const Word slot = layout->direct_rw_images.front();
    require(rsrc && !(*rsrc & 1) && slot + 8 <= ((*rsrc >> 1) & 31),
            "invalid_indexed_compute_users");
    for (Word i = 0; i < descriptor.size(); ++i)
        require(register_value(grid.registers,0x2e40+slot+i) == descriptor[i],
                "unverified_indexed_compute_image");

    IndexedComputeImage image{};
    if (descriptor[3] >> 28 == 0xa) {
        const auto v = scoped_volume_layout(descriptor);
        image = {{v.address,v.bytes},{},v.width,v.height,v.depth,2,true};
    } else {
        const auto a = scoped_storage_array(descriptor);
        image = {{a.address,a.bytes},{},a.width,a.height,a.layers,a.texel_bytes,false};
    }
    const auto range = image.range;
    require(range.bytes <= (128u << 20), "invalid_indexed_compute_texture_extent");
    auto disjoint = [&](BufferRange other) {
        if (!other.bytes) return;
        const bool overlaps = range.address < other.address ?
            other.address - range.address < range.bytes : range.address - other.address < other.bytes;
        if (overlaps)
            throw Error{"indexed_compute_image_alias",grid.offset,range.address,range.bytes,"resource"};
    };
    disjoint({program.header_address,program.header.size()});
    disjoint({program.code_address,program.code.size()});
    for (const auto* b : {&capture.commands,&capture.vertex,&capture.fragment})
        disjoint({b->address,b->words.size()*sizeof(Word)});
    disjoint(buffers.eud);
    for (const auto& b : buffers.buffers) disjoint({b.address,b.bytes.size()});
    for (auto r : buffers.reads) disjoint(r);
    for (auto w : buffers.writes) disjoint(w);

    // The whole padded allocation is written back. Neither a subspan nor
    // a union of adjacent allocations confers ownership of that allocation.
    auto exact = [&](std::span<const Snapshot> memory) {
        const auto it = std::ranges::find(memory,range.address,&Snapshot::address);
        require(it != memory.end() && it->data.size() == range.bytes, "indexed_write_extent_mismatch");
        return resource_range(range.address,range.bytes,memory);
    };
    std::vector<Snapshot> initial;
    for (const auto& r : capture.resources) initial.push_back({r.address,r.bytes});
    exact(initial);
    image.bytes = exact(current);
    return image;
}
}
