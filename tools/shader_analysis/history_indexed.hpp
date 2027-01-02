#pragma once

#include "../../experiments/gpu/indexed_shader.hpp"
#include "../../experiments/gpu/offline_display.hpp"
#include "../../experiments/live/scoped_indexed_draw.hpp"
#include <map>
#include <set>

namespace ps5::gpu::history {
// The indexed display decoders prove the actual fetches and exports through
// END. A program pair alone says nothing about stores or the mask plane.
struct IndexedDrawProof {
    // Only immutable program allocations and the sampled image can be
    // shared, once per draw in exactly the same role. All other inputs,
    // tables, timestamps and destinations stay reserved.
    enum class Owner { exclusive, vertex_header, vertex_code, pixel_header, pixel_code, texture };
    using Owners = std::map<Address, Owner>;

    const SubmissionCapture& submission; // Original registrations, without journal ranges.
    const CommandEvent& draw;
    std::span<const Snapshot> memory;
    const OfflineDisplay& port;
    std::span<const BufferRange> programs;
    Owners used;
    std::set<Word> fresh{};

    static void check(bool ok) {
        if (!ok) throw Error{"unproven_launch_writes", 0};
    }

    // Every operand has its own complete owner. extend() already proved that
    // all snapshots are disjoint, including the journal's extra ranges.
    auto claim(Address base, size_t bytes, Owner role = Owner::exclusive) {
        const auto it = std::ranges::find(memory, base, &Snapshot::address);
        check(base && it != memory.end() && it->data.size() == bytes);
        const auto [owner, inserted] = used.emplace(base, role);
        check(inserted || (role != Owner::exclusive && owner->second == role));
        for (size_t i = 0; i < port.addresses.size(); ++i)
            DisplayUse{port, port.start + Word(i)}.check_write(base, bytes, draw.offset);
        return it->data;
    }

    // Track provenance only. Values always come from the original reducer,
    // which retains the preceding child and parent state across retirement.
    void setup(std::span<const Packet> packets) {
        bool instances = false, base = false, capacity = false;
        for (const auto& p : packets) {
            if (p.opcode == 0x35) {
                // CX may retain the waited attachment layout. Recheck its
                // current values, but require new program pairs, user banks,
                // topology and index setup after the preceding launch.
                std::erase_if(fresh, [](Word reg) { return reg < 0xa000 || reg >= 0xa400; });
                instances = base = capacity = false;
                continue;
            }
            if (p.opcode == 0x2f) instances = true;
            if (p.opcode == 0x26) base = true;
            if (p.opcode == 0x13) capacity = true;
            if (p.opcode == 0x7a) fresh.insert(0xc243);
            if (p.opcode == 0x76 && p.offset) {
                // Only the initial queue bank precedes the wait. Graphics
                // user writes cannot supply a partial program or control.
                const auto packet = std::span(submission.commands.words).subspan(p.offset, 1+p.payload.size());
                check(runtime::live_profile::scoped_graphics_user_write(packet));
                for (size_t i = 1; i < p.payload.size(); ++i)
                    check(fresh.insert(p.first_register+i-1).second);
            }
            const Word bank = p.opcode == 0x63 ? 0x2c00 : p.opcode == 0x64 ? 0xc000 : 0xa000;
            for (size_t i = 0; i < p.pairs.size(); i += 2) {
                const auto reg = bank + p.pairs[i];
                const bool first = fresh.insert(reg).second;
                if (reg == 0x2c08 || reg == 0x2cc8)
                    check(first && i+2 < p.pairs.size() && p.pairs[i+2] == p.pairs[i]+1);
                if (reg == 0x2c09 || reg == 0x2cc9)
                    check(first && i >= 2 && p.pairs[i-2]+1 == p.pairs[i]);
            }
        }
        check(instances && base && capacity);
    }

    Word get(Word reg) const {
        check(fresh.contains(reg));
        return draw.require(reg);
    }

    auto shader(bool primitive) {
        namespace indexed = ps5::runtime::live_profile::indexed_detail;
        const Word reg = primitive ? 0xc8 : 8;
        const Word low = get(0x2c00+reg), high = get(0x2c01+reg);
        check(high <= 255);
        const auto program = indexed::program(submission, {{reg, low}, {reg+1, high}}, primitive, draw.offset);
        check(program.entry == program.code.address && !(program.header.bytes.size() % 8) &&
              !(program.code.bytes.size() % 16) && program.code.bytes.size() <= 524288);
        claim(program.header.address, program.header.bytes.size(),
              primitive ? Owner::vertex_header : Owner::pixel_header);
        claim(program.entry, program.code.bytes.size(), primitive ? Owner::vertex_code : Owner::pixel_code);
        return indexed_words(program.instructions(), primitive ? "vertex" : "fragment");
    }

    void bindings() {
        const auto& index = draw.operands();
        check(!index.automatic && !index.predicated && !index.initiator && index.instances == 1 &&
              !(index.count % 3) && !(get(0xc243) & 0xc0) && get(0xc242) == 4 &&
              !draw.get(0xc24b).value_or(0));
        // DrawState checked capacity, width and alignment. A capture needs
        // only the selected interval, which can start inside that capacity.
        const auto raw = claim(index.address, index.bytes);
        const auto offset = get(vertex_base_register);
        std::vector<Word> indices(index.count);
        for (size_t j = 0; j < indices.size(); ++j) {
            std::memcpy(&indices[j], raw.data()+j*index.width, index.width);
            check(indices[j] <= UINT32_MAX-offset);
            indices[j] += offset;
        }

        const auto vertex = decode_indexed_fetch(shader(true));
        const auto fragment = decode_indexed_fragment(shader(false));
        check(fragment == IndexedVariant::interpolated || fragment == IndexedVariant::modulation);
        check(get(0x2c8b) == 0x30010 && get(0x2c0b) == 0x20);
        std::array<Word,8> users, image;
        for (Word i = 0; i < users.size(); ++i) {
            users[i] = get(0x2c8c+i);
            image[i] = get(0x2c0c+i);
        }
        const auto attr = resolve_indexed_attributes(users, indices,
            [&](Address at, size_t size) { return claim(at, size); }, AttributeMetadata::scoped_padding);
        check(vertex.accepts_stream(attr.stream_id));
        check(indexed_unit_image(image) && get(0x2c14) == 0x92 && get(0x2c15) == 0xfff000 &&
              get(0x2c16) == 0x6500000 && !get(0x2c17));
        claim(Address(image[0]) << 8, 256, Owner::texture);
        const auto control = get(0x2c19);
        check(control >> 16 == 16 && get(0x2c1a) == 1 && get(0x2c1b) == 0x4dfac);
        const Address uniform = get(0x2c18) | (Address(control & 65535) << 32);
        check(!(uniform % 4));
        claim(uniform, 16);
    }

    // Reserve even unselected declarations before the first launch.
    // Declared code may cover only part of another allocation.
    static std::vector<BufferRange> declarations(const SubmissionCapture& submission) {
        using program_detail::read_field;
        std::vector<BufferRange> ranges;
        for (const auto& r : submission.resources) {
            if (r.bytes.size() < 96 || read_field(r, 0, 4) != 0x34333231 || read_field(r, 4, 4) != 24)
                continue;
            ranges.push_back({r.address, r.bytes.size()});
            ranges.push_back({read_field(r, 16, 8), size_t(read_field(r, 68, 4))});
        }
        return ranges;
    }

    static bool outside_programs(std::span<const BufferRange> programs, BufferRange owner) {
        return std::ranges::all_of(programs, [&](BufferRange r) {
            return r.address < owner.address ? owner.address-r.address >= r.bytes
                                             : r.address-owner.address >= owner.bytes;
        });
    }

    // The tiled display layout in scoped_indexed_draw.hpp uses FMASK at
    // the color base and an independent 4 KiB CMASK per 1024x512 region.
    // Reserve both full extents even for a scissored draw.
    Address attachments(Address color, Address previous_mask) {
        auto c = [&](Word reg) { return get(0xa000+reg); };
        auto address = [&](Word lo, Word hi) {
            check(c(hi) <= 255);
            return (Address(c(hi)) << 40) | (Address(c(lo)) << 8);
        };
        check(!port.mode && !port.format && address(0x318,0x390) == color && address(0x321,0x3a0) == color &&
              !c(0x31b) && c(0x31c) == 0xa828 && !c(0x31d) && c(0x31e) == 0x48 &&
              !c(0x323) && !c(0x324) && !address(0x325,0x3a8) && c(0x3b8) == 0x4dc6c000 &&
              c(0x3b0) == (((port.width-1) << 14) | (port.height-1)));
        check(c(0x2d5) == 0x02002000 && c(0x1e0) == indexed_source_over &&
              c(0x8e) == 15 && c(0x8f) == 15 && c(0x1c5) == 4 && !c(0x200) && !c(0x201) &&
              c(0x203) == 0x10 && c(0x204) == 0x1080000 && c(0x205) == 0x240 && c(0x292) == 2 &&
              c(0x1b6) == 2 && c(0x1b3) == 2 && c(0x1b4) == 2 && c(0x1b8) == 0x1000000);
        // Only a verified history from serial one can use QueueState
        // defaults (IndexedRasterQueue::initial) for untouched controls.
        check(draw.get(0xa202).value_or(0xcc0010) == 0xcc0010);
        for (Word reg : {0xa000, 0xa2e5, 0xa2e6, 0xa2f8})
            check(!draw.get(reg).value_or(0));
        for (Word reg : {0x2c48, 0x2c88, 0x2d08, 0x2d48})
            check(!draw.get(reg) && !draw.get(reg+1));
        const Address mask = address(0x31f,0x398);
        const size_t bytes = 4096ull * ((port.width+1023)/1024) * ((port.height+511)/512);
        check(!(mask % 4096));
        // The same wait fixes the color slot, dimensions and both extents.
        // Continue writing the reserved planes without reading their old
        // snapshots or making either available to another consumer.
        if (previous_mask) check(mask == previous_mask);
        else claim(mask, bytes);
        check(outside_programs(programs, {mask, bytes}));
        check(outside_programs(programs, {color, port.allocation_size()}));
        return mask;
    }
};
} // namespace ps5::gpu::history
