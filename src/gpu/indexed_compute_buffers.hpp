#pragma once

#include "gpu/indexed_user_data.hpp"
#include "gpu/shader/indexed_program.hpp"

#include <bit>
#include <cstring>

namespace ps5::gpu {
struct IndexedComputeAccess {
    std::array<Word,4> descriptor;
    bool read, written;
    bool specialized{};
};

struct IndexedComputeBuffers {
    BufferRange eud;
    // One borrowed view per reflected guest element, in binding order.
    std::vector<BufferView> buffers;
    std::vector<BufferRange> reads, writes;
    std::vector<std::array<Word,4>> direct_samplers{};
};

// The caller authenticates the compiled module, dispatch and reflected access
// flags. Match original_descriptors here, before any compiler normalization.
// Mixed tables admit image and sampler declarations, but only declared
// buffer slots can prove V#s. Image and sampler use needs separate validation.
// The submission owner still checks live mappings and commits the final bytes.
inline IndexedComputeBuffers resolve_indexed_compute_buffers(
        const SubmissionCapture& capture, const GridStep& grid, std::span<const Snapshot> current,
        std::span<const IndexedComputeAccess> accesses, bool mixed = false) {
    static_assert(std::endian::native == std::endian::little);
    auto require = [&](bool ok, const char* reason) {
        if (!ok) throw Error{reason, grid.offset, 0, 0, "resource"};
    };
    const auto program = bind_indexed_program(capture.resources,grid);
    auto unchanged = [&](Address address, std::span<const uint8_t> bytes) {
        require(std::ranges::equal(bytes,resource_range(address,bytes.size(),current)),
                "changed_indexed_shader");
    };
    unchanged(program.header_address,program.header);
    unchanged(program.code_address,program.code);
    const auto layout = mixed ? captured_compute_layout(program.header_address,program.header)
                              : indexed_compute_layout(program.header_address,program.header);
    require(layout && !accesses.empty() &&
            accesses.size() <= layout->buffers.size() + layout->direct_buffers.size(),
            "invalid_indexed_compute_layout");

    const auto rsrc = register_value(grid.registers,0x2e13);
    require(rsrc && !(*rsrc & 1), "invalid_indexed_compute_users");
    const Word count = (*rsrc >> 1) & 31;
    std::array<Word,32+128> words{};
    for (Word i = 0; i < count; ++i) {
        const auto value = register_value(grid.registers,0x2e40+i);
        require(value.has_value(), "missing_indexed_compute_user");
        words[i] = *value;
    }
    IndexedComputeBuffers result{};
    std::vector<Snapshot> initial;
    for (const auto& r : capture.resources) initial.push_back({r.address,r.bytes});
    auto overlaps = [](BufferRange a, BufferRange b) {
        return a.address < b.address ? b.address-a.address < a.bytes : a.address-b.address < b.bytes;
    };
    auto check_input = [&](BufferRange range) {
        require(!overlaps(range,{program.header_address,program.header.size()}) &&
                !overlaps(range,{program.code_address,program.code.size()}) &&
                !overlaps(range,{capture.commands.address,capture.commands.words.size()*4}),
                "indexed_compute_buffer_alias");
    };
    if (layout->words) {
        require(layout->pointer+2 <= count, "invalid_indexed_compute_users");
        const Address pointer = words[layout->pointer] | (Address(words[layout->pointer+1]) << 32);
        require(pointer && !(pointer % 4), "invalid_indexed_compute_pointer");
        result.eud = {pointer,layout->words*4};
        check_input(result.eud);
        const auto table = resource_range(pointer,result.eud.bytes,initial);
        require(std::ranges::equal(table,resource_range(pointer,result.eud.bytes,current)),
                "changed_indexed_compute_table");
        std::memcpy(words.data()+32,table.data(),table.size());
    }
    for (Word index : layout->direct_images)
        require(index + 8 <= count, "invalid_indexed_compute_users");
    for (Word index : layout->direct_samplers) {
        require(index <= count && count-index >= 4, "invalid_indexed_compute_users");
        result.direct_samplers.push_back({words[index],words[index+1],words[index+2],words[index+3]});
    }

    auto exact = [](BufferRange range, std::span<const Snapshot> memory) {
        const auto it = std::ranges::find(memory,range.address,&Snapshot::address);
        return it != memory.end() && it->data.size() == range.bytes;
    };
    size_t remaining = 128u << 20;
    for (const auto& access : accesses) {
        require(access.read || access.written, "invalid_indexed_compute_access");
        const auto& d = access.descriptor;
        bool matched = false, writable = false;
        auto match = [&](Word start, const auto& offsets, const auto& rw) {
            for (Word offset : offsets) {
                require(start || offset+4 <= count, "invalid_indexed_compute_users");
                if (!std::equal(d.begin(),d.end(),words.begin()+start+offset)) continue;
                require(!matched, "ambiguous_indexed_compute_descriptor");
                matched = true;
                writable = std::ranges::find(rw,offset) != rw.end();
            }
        };
        match(0,layout->direct_buffers,layout->direct_rw_buffers);
        match(32,layout->buffers,layout->rw_buffers);
        require(matched && (!access.written || writable), "unverified_indexed_compute_descriptor");

        // Same linear control/stride pairs as the paused V# capture. Reject
        // missing type words, address swizzles and unsupported formats.
        const Address base = d[0] | (Address(d[1] & 0xffff) << 32);
        const Word stride = d[1] >> 16;
        const bool typed = (stride == 1 && d[3] == 0x5004) ||
            (stride == 2 && (d[3] == 0xb004 || d[3] == 0xb204)) ||
            (stride == 4 && (d[3] == 0x14004 || d[3] == 0x14204)) ||
            ((stride == 4 || stride == 16) && d[3] == 0x5204) ||
            (stride == 256 && d[3] == 0x14204) || (stride == 16 && d[3] == 0x4dfac);
        const Address size = Address(stride) * d[2];
        require(typed && base && !(base % std::min(stride,4u)) && size && size <= remaining,
                "invalid_indexed_compute_buffer");
        check_resource_range(base,size);
        const BufferRange range{base,size_t(size)};
        check_input(range);
        // A constant lane may share the beginning of the immutable table.
        // Reads use the same verified bytes. No write may touch that table.
        if (access.written)
            require(!overlaps(range,result.eud), "indexed_compute_buffer_alias");
        for (auto w : result.writes)
            require(!overlaps(w,range), "indexed_compute_buffer_alias");
        if (access.written) {
            for (auto r : result.reads)
                require(!overlaps(r,range), "indexed_compute_buffer_alias");
            require(exact(range,initial) && exact(range,current), "indexed_write_extent_mismatch");
            result.writes.push_back(range);
        }
        // A previous acquired pass may have changed data, never the EUD.
        const auto original = resource_range(base,size,initial);
        if (access.specialized)
            require(access.read && !access.written &&
                    std::ranges::equal(original,resource_range(base,size,current)),
                    "changed_indexed_compute_constant");
        result.buffers.push_back({base,stride,d[2],resource_range(base,size,current)});
        if (access.read) result.reads.push_back(range);
        remaining -= size;
    }
    return result;
}
}
