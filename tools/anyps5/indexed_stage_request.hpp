#pragma once

#include "capture_request.hpp"
#include "../../experiments/live/scoped_indexed_draw.hpp"
#include "SceShaders.hpp"
#include "gpu/indexed_fetch.hpp"

namespace {
namespace indexed_request {
using ps5::runtime::live_profile::IndexedPassBindings;
namespace detail = ps5::runtime::live_profile::indexed_detail;

// The pass was reduced by scoped_indexed_draws. Never borrow register values
// from a later draw or from the final persistent SH bank.
struct Registers {
    const IndexedPassBindings& pass;

    std::optional<Word> get(Word absolute) const {
        auto find = [](const auto& bank, Word offset) -> std::optional<Word> {
            auto it = bank.find(offset);
            if (it == bank.end()) return {};
            return it->second;
        };
        if (absolute - 0x2c00u < 0x400) return find(pass.sh, absolute - 0x2c00);
        if (absolute - 0xa000u < 0x400) return find(pass.cx, absolute - 0xa000);
        if (absolute - 0xc000u < 0x400) return find(pass.uc, absolute - 0xc000);
        return {};
    }
};

struct Stage {
    ps5::gpu::ShaderAllocation allocation;
    std::vector<Word> code, users;
    ShaderFloatMode mode;
    ps5::gpu::IndexedFetchLayout layout;

    Stage(const SubmissionCapture& capture, Registers regs, bool vertex, bool retained)
        : allocation(detail::program(capture, regs.pass.sh, vertex, regs.pass.draw)),
          code(words_from(allocation.code)) {
        const Word resource = vertex ? 0x8a : 0xa;
        const auto count = require_user_count(regs, resource+1);
        users = user_words(regs, resource+2, count);
        // The header's adjacent LO/HI pair and all relocated sections have
        // already been checked by program(). Verify RSRC1/2 independently.
        const auto& h = allocation.header;
        using ps5::gpu::program_detail::read_field;
        const Word reg = vertex ? 0xc8 : 8;
        const auto declared = ps5::gpu::indexed_capture_layout(
            h, reg, detail::get(regs.pass.sh,reg), detail::get(regs.pass.sh,reg+1));
        if (!declared || (declared->extended_words && retained))
            throw std::runtime_error("unsupported_indexed_stage_layout");
        layout = declared->direct;
        if (declared->extended_words) {
            std::vector<ps5::gpu::Snapshot> memory;
            for (const auto& r : capture.resources) memory.push_back({r.address,r.bytes});
            // RequestMemoryView will resolve actual SMEM reads from these
            // same bounded snapshots. Never append the table to the SGPRs.
            ps5::gpu::indexed_extended_table(*declared,users,memory,regs.pass.draw);
        }
        for (Word i = 0; i < 32; ++i)
            if ((layout.direct_buffers[i] && i+4 > count) || (layout.direct_images[i] && i+8 > count))
                throw std::runtime_error("short_indexed_descriptor_bank");
        // Capture only follows memory-bearing descriptors. Samplers also
        // occupy four user words and must fit before the compiler sees them.
        for (Word i = 0; i < 32; ++i)
            if (layout.direct_samplers[i] && i+4 > count)
                throw std::runtime_error("short_indexed_sampler_bank");
        const auto table = read_field(h,32,8) - h.address;
        std::optional<Word> flags, user;
        for (size_t i = 0; i < h.bytes[92]; ++i) {
            const auto slot = ps5::gpu::program_detail::read_field(h, table+8*i, 4);
            if (slot != resource && slot != resource+1) continue;
            auto& value = slot == resource ? flags : user;
            if (value) throw std::runtime_error("ambiguous_indexed_stage_resources");
            value = ps5::gpu::program_detail::read_field(h, table+8*i+4, 4);
            if (regs.get(0x2c00+slot) != value)
                throw std::runtime_error("mismatched_indexed_stage_resources");
        }
        if (!flags || !user) throw std::runtime_error("missing_indexed_stage_resources");
        mode = {(*flags >> 12) & 255, bool(*flags & (1u << 21)), bool(*flags & (1u << 23)),
                bool(*flags & (1u << (vertex ? 31 : 29)))};
    }

    ShaderBinary binary(ShaderStage stage) const {
        const auto offset = (allocation.entry - allocation.code.address) / sizeof(Word);
        return {stage, allocation.entry, std::span(code).subspan(offset), allocation.header.address,
                std::as_bytes(std::span(allocation.header.bytes))};
    }
};

struct VertexRange { Word base, minimum, maximum; };

// Resolve non-static semantics against the effective index interval. A
// resource can be shared by multiple attributes with different offsets.
inline ShaderVertexStageInfo vertex_inputs(const Stage& vs, const IndexedPassBindings& pass,
                                          std::span<const ps5::gpu::Snapshot> memory, VertexRange& range,
                                          bool retained=false) {
    using ps5::gpu::resource_range;
    const auto& h = vs.allocation.header;
    auto field = [&](size_t at, size_t bytes) { return ps5::gpu::program_detail::read_field(h, at, bytes); };
    const auto count = vs.layout.semantics.size();
    ShaderVertexStageInfo info{};
    info.paClVsOutCntl = require_context(Registers{pass}, 0x207);
    info.fetchEmbedded = true;
    info.fetchBufferReg = vs.layout.buffers;
    info.fetchAttribReg = vs.layout.attributes;
    auto pointer = [&](Word slot) {
        if (slot+1 >= vs.users.size()) throw std::runtime_error("short_indexed_vertex_bank");
        const Address address = vs.users[slot] | (Address(vs.users[slot+1]) << 32);
        if (!address || address % 4 || address >= (Address{1}<<48))
            throw std::runtime_error("invalid_indexed_vertex_table");
        return address;
    };
    const auto table = pointer(info.fetchBufferReg), attributes = pointer(info.fetchAttribReg);
    const auto& p = pass.index;
    const auto raw = resource_range(p.address, p.bytes, memory);
    const auto base = detail::get(pass.uc, 0x24a);
    Word minimum = UINT32_MAX, maximum = 0;
    for (size_t i = 0; i < raw.size(); i += p.width) {
        Word value = 0;
        std::memcpy(&value, raw.data()+i, p.width);
        if (value > UINT32_MAX-base) throw std::runtime_error("indexed_vertex_overflow");
        minimum = std::min(minimum, value+base);
        maximum = std::max(maximum, value+base);
    }
    range = {base, minimum, maximum};
    const auto inputs = field(48,8) - h.address;
    for (Word i = 0; i < count; ++i) {
        static_assert(sizeof(ShaderSemantic) == 4);
        ShaderSemantic semantic;
        std::memcpy(&semantic, h.bytes.data()+inputs+4*i, 4);
        if (!semantic.size_in_elements || semantic.size_in_elements > 4 ||
            semantic.hardware_mapping + semantic.size_in_elements > 256)
            throw std::runtime_error("invalid_indexed_semantic");
        const auto attr = detail::load<Word>(resource_range(attributes+4*semantic.semantic,4,memory),0);
        auto& fields = info.resources[i].fields;
        std::memcpy(fields.data(), resource_range(table+16*(attr&31),16,memory).data(),16);
        const Address address = fields[0] | (Address(fields[1]&65535)<<32);
        const Word stride = fields[1] >> 16, offset = (attr >> 14)&4095;
        if (const Word format = (attr >> 5)&511) {
            const Word channels = (format&3)+1;
            const Word selectors = 4 | ((channels>1 ? 5 : 0)<<3) | ((channels>2 ? 6 : 0)<<6) |
                                   ((channels>3 ? 7 : 1)<<9);
            fields[3] = (fields[3]&~0x7ffffu) | ((format>>2)<<12) | selectors;
        }
        const Word format = (fields[3]>>12)&127;
        if (!format || format > 77) throw std::runtime_error("unsupported_indexed_buffer_format");
        const Word bytes = format <= 6 ? 1 : format <= 19 ? 2 : format <= 61 ? 4 :
                           format <= 71 ? 8 : format <= 74 ? 12 : 16;
        const Word instance = (attr>>26)&1;
        const Word first = instance ? 0 : minimum, last = instance ? p.instances-1 : maximum;
        const bool prefix = retained && ps5::gpu::indexed_instance_prefix(attr,fields[3]);
        if (!address || stride >= 16384 || !fields[2] || (last >= fields[2] && !prefix) || offset+bytes > stride)
            throw std::runtime_error("invalid_indexed_vertex_extent");
        ps5::gpu::check_resource_range(address, Address(fields[2])*stride);
        resource_range(address+offset+Address(first)*stride, Address(std::min(last,fields[2]-1)-first)*stride+bytes, memory);
        fields[0] = Word(address+offset);
        fields[1] = (fields[1]&0xffff0000) | Word((address+offset)>>32);
        info.resourcesDst[i] = {int(semantic.hardware_mapping), int(semantic.size_in_elements),
                                int(semantic.semantic), instance};
        ++info.resourcesNum;
    }
    return info;
}

// Build both linked requests synchronously. The capture must be the immutable
// one used by the common pass reducer. Compilation and verification of every
// reflected binding remain the consumer's responsibility.
inline void with_requests(const SubmissionCapture& capture, const IndexedPassBindings& pass, auto&& consume,
                          bool retained=false) {
    const Registers regs{pass};
    const auto& p = pass.index;
    const auto stages = require_context(regs, 0x2d5);
    validate_vertex_route(regs);
    if ((stages & 0x20) || regs.get(0xc242) != 4 || regs.get(0xc24b).value_or(0) ||
        detail::get(pass.uc,0x24a) > INT32_MAX || p.automatic || p.predicated || p.initiator ||
        !p.instances || !p.count || p.count%3 || p.count > ps5::gpu::generic_vertex_budget/p.instances ||
        (p.width != 2 && p.width != 4) || p.bytes != Address(p.count)*p.width ||
        !p.base || p.base%p.width || p.base > (Address{1}<<48)-Address(p.capacity)*p.width ||
        p.first > p.capacity || p.count > p.capacity-p.first || p.address != p.base+Address(p.first)*p.width)
        throw std::runtime_error("unsupported_indexed_draw_state");
    ps5::gpu::validate_submission(capture);
    const Stage vs(capture,regs,true,retained), ps(capture,regs,false,retained);
    auto pixel = decode_pixel_context(regs, header_input_count(ps.allocation.header));
    pixel.targetExportMapping = export_mappings(regs,true);

    std::vector<ps5::gpu::Snapshot> snapshots;
    std::vector<MemoryRegion> memory;
    for (const auto& resource : capture.resources) {
        snapshots.push_back({resource.address,resource.bytes});
        memory.push_back({resource.address,std::as_bytes(std::span(resource.bytes))});
    }
    VertexRange range{};
    const auto vertex = vertex_inputs(vs,pass,snapshots,range,retained);
    const std::array linked{
        LinkedProgram{ProgramRole::Main,vs.binary(ShaderStage::Vertex),0x8c,8,vs.users},
        LinkedProgram{ProgramRole::Fragment,ps.binary(ShaderStage::Fragment),0xc,0,ps.users}};
    const GraphicsDrawParameters params{p.address,p.count,p.width,p.instances};
    const GraphicsCompileContext vg{8,linked,std::nullopt,std::nullopt,params,std::nullopt,false};
    const GraphicsCompileContext pg{0,linked,std::nullopt,std::nullopt,params,std::nullopt,false};
    const GuestContext vc{stages & 0x400000 ? 32u : 64u,8,vs.users,std::nullopt,std::nullopt,
                          vertex,memory,vs.mode,{},{}};
    const GuestContext pc{pixel.wave32 ? 32u : 64u,0,ps.users,std::nullopt,pixel,
                          std::nullopt,memory,ps.mode,{},{}};
    // Keep both ballot words for wave64 until the vertex translator can
    // prove a lane-independent result. This is an intermediate SPIR-V
    // width, not a claim about the device's native SIMD group size.
    auto vertex_target = Target();
    vertex_target.subgroupSize = vc.waveSize;
    consume(RecompileRequest{linked[0].binary,vc,vertex_target,{0,0,0,124},vg,false},
            RecompileRequest{linked[1].binary,pc,Target(true),{0,0,0,128},pg,false}, range);
}
}
}
