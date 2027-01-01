#pragma once
#include "archive_vertex.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include "gpu/shader/fragment_resource.hpp"
#include "gpu/buffer_view.hpp"
#include "../../experiments/gpu/shader_preparation.hpp"

namespace archive_graphics {
// CPU only. Resolve the same automatic draw again on every evaluation.
// The ordinary archive replay has no registration in VertexState, and
// cannot supply this proof by passing a mode or a program address.
class VertexCounterLink {
    using Capture = ps5::gpu::SubmissionCapture;
    using Request = VertexCounterRequest;
    using Word = ps5::gpu::Word;

public:
    struct Mode {
        Word bits;
        bool dx10_clamp, ieee, fp16_overflow;
        bool operator==(const Mode&) const = default;
    };

private:
    struct Program {
        ps5::gpu::Origin origin;
        Word queue, sequence;
        uint64_t submit, commands;
        size_t packet;
        Word stages, rsrc1, rsrc2;
        ps5::gpu::Resource header, code;
        std::vector<Word> users;
        bool operator==(const Program&) const = default;

        unsigned width() const { return (stages & 0x00400000u) ? 32u : 64u; }

        // Pinned AgcDriver ShaderRegistry.cpp DecodeFloatMode, type 2.
        // Type 1 uses a different register and overflow bit.
        Mode mode() const {
            return {(rsrc1 >> 12) & 255, bool(rsrc1 & (1u << 21)),
                    bool(rsrc1 & (1u << 23)), bool(rsrc1 & (1u << 31))};
        }
    } program;
    Request::Draw draw;

    VertexCounterLink(Program p, Request::Draw d) : program(std::move(p)), draw(std::move(d)) {}

    // validate_capture has already excluded overlapping snapshots. Resolve
    // one registration across both profiles before decoding any code.
    static ps5::gpu::ShaderAllocation registration(const Capture& capture,
                                                   ps5::gpu::fragment_resource::Binding binding) {
        using namespace ps5::gpu;
        namespace fr = fragment_resource;
        using namespace program_detail;
        const auto entry = binding.entry();
        const Resource* header = nullptr;
        Address base = 0, length = 0;
        for (const auto& r : capture.resources) {
            const auto size = r.bytes.size();
            if (size < 96 || r.bytes[90] != uint8_t(fr::Stage::primitive) ||
                read_field(r,0,4) != 0x34333231 || read_field(r,4,4) != 0x18) continue;
            const auto code = read_field(r,16,8), bytes = read_field(r,68,4);
            if (entry < code || entry-code >= bytes) continue;
            if (header) throw Error{"ambiguous_primitive_header",binding.offset,entry};
            if (bytes <= 800) {
                if (!fr::match(r,binding,fr::Stage::primitive))
                    throw Error{"missing_primitive_header",binding.offset,entry};
            } else {
                // ScopedShader permits backward nested relocations and an
                // absent user section. Sections::indexed checks that layout
                // only. No indexed fetch or vertex reuse is inferred here.
                if (!r.address || r.address % 8 || size > 65536 || read_field(r,64,4) != size ||
                    !code || code == r.address || code % 256 || bytes % 4 || bytes > max_submission_bytes ||
                    !relocated_program(r,0xc8,binding.lo,binding.hi,Sections::indexed))
                    throw Error{"invalid_counter_registration",binding.offset,entry};
                check_resource_range(r.address,size);
                check_resource_range(code,bytes);
            }
            header = &r;
            base = code;
            length = bytes;
        }
        if (!header) throw Error{"missing_primitive_header",binding.offset,entry};
        return shader_allocation(capture,*header,base,length,entry,binding.offset,"invalid_primitive_code");
    }

    template<class Consume>
    static auto resolve(const Capture& capture, size_t packet, const Program* prior, Consume consume) {
        using namespace ps5::gpu;
        namespace fr = fragment_resource;
        fr::validate_capture(capture);
        std::vector<Snapshot> memory;
        for (const auto& r : capture.resources) memory.push_back({r.address,r.bytes});
        // Start from unknown SH state. Never pair a separately supplied
        // CommandEvent with another capture or use the final register bank.
        // reduce() admits only three vertices. Ordered mixed reduction
        // supplies the generic vertex budget, but this proof still accepts
        // only unpredicated automatic draws, with no synchronization writes.
        const auto events = CommandReducer{}.reduce_ordered(
            {capture.commands.words,memory},capture.commands.address,DrawSupport::mixed);
        const CommandEvent* it = nullptr;
        for (const auto& event : events) {
            const auto* draw = std::get_if<CommandEvent>(&event);
            if (!draw || !draw->is_reduced_draw() || !draw->operands().automatic ||
                draw->operands().predicated || draw->operands().instances != 1 ||
                draw->operands().initiator != 2 || draw->first_vertex())
                throw Error{"unsupported_draw",packet};
            if (draw->offset == packet) it = draw;
        }
        if (!it || it->require(vertex_base_register) || it->require(0xc242) != 4)
            throw Error{"invalid_counter_draw",packet};
        const auto stages = it->require(0xa2d5);
        // Restrict the contiguous route to the nonlegacy passthrough
        // configuration, with the primitive wave-width bit either way.
        if ((stages & ~0x00400000u) != 0x02002000u)
            throw Error{"unsupported_counter_route",packet};
        const auto binding = fr::reduced_draw_binding(capture,*it,true);
        const auto registered = registration(capture,binding);
        const auto& header = registered.header;
        using program_detail::read_field;
        const auto table = read_field(header,32,8)-header.address;
        std::array<std::optional<Word>,2> resources;
        for (unsigned j = 0; j < header.bytes[92]; ++j) {
            const auto at = table+8*j;
            const auto slot = read_field(header,at,4);
            if (slot != 0x8a && slot != 0x8b) continue;
            auto& field = resources[slot-0x8a];
            if (field) throw Error{"ambiguous_counter_resources",packet};
            field = read_field(header,at+4,4);
            if (it->get(0x2c00+slot) != field) throw Error{"mismatched_counter_resources",packet};
        }
        if (!resources[0] || !resources[1]) throw Error{"missing_counter_resources",packet};
        Program p{capture.origin,capture.queue_id,capture.sequence,capture.submit_pc,capture.commands.address,
                  packet,stages,*resources[0],*resources[1],header,registered.code,{}};
        const unsigned count = ((p.rsrc2 >> 1) & 31) | ((p.rsrc2 >> 22) & 32);
        if (!count || count > 32 || (p.rsrc2 >> 28)) throw Error{"invalid_counter_users",packet};
        for (unsigned j = 0; j < count; ++j) p.users.push_back(it->require(0x2c8c+j));
        if (prior && p != *prior) throw Error{"stale_counter_program",packet};
        // Only binary32 nearest with flush-in/out. The oracle rejects
        // subnormal operands/results, overflow and exceptional values.
        // DX10/IEEE cannot substitute an exceptional result in this
        // domain. No half operations occur. Retain all flags for reuse.
        if (p.mode().bits & 0x33u) throw Error{"invalid_loop_float_mode",packet};

        const auto offset = binding.entry()-p.code.address;
        std::vector<Word> words((p.code.bytes.size()-offset)/4);
        std::memcpy(words.data(),p.code.bytes.data()+offset,words.size()*4);
        VertexState state{.base=binding.entry(),.users=p.users,.memory=memory};
        try {
            // Obtain the stop from these exact instructions. Delay the
            // range until after matching so zero draws also yield a request.
            (void)vertex_msl(ShaderRecompiler::RdnaInstructionDecoder{}.Decode(words),state);
        } catch (const Request& request) {
            state.vertex_count = it->count;
            return consume(p,request,state);
        }
        throw Error{"unproven_counter_join",packet};
    }

public:
    Mode mode() const { return program.mode(); }

    static VertexCounterLink bind(const Capture& capture, size_t packet) {
        return resolve(capture,packet,nullptr,[](Program& p, const Request& request, VertexState state) {
            auto evidence = request.validate_join(state);
            return VertexCounterLink(std::move(p),std::move(evidence));
        });
    }

    Request::Wave evaluate(const Capture& capture, unsigned first = 0) const {
        return resolve(capture,program.packet,&program,[&](const Program& p, const Request& request, VertexState state) {
            return request.evaluate(state,draw,first,p.width(),p.mode().bits,true);
        });
    }

    // Publish only after the entire draw succeeds. Retain one wave for
    // inspection regardless of the number of vertices in the submission.
    struct Evaluation {
        unsigned waves;
        Request::Wave last;
    };

    Evaluation evaluate_all(const Capture& capture) const {
        return resolve(capture,program.packet,&program,[&](const Program& p, const Request& request, VertexState state) {
            const auto width = p.width();
            const auto current = request.checked_evaluation(state,draw,0,width,p.mode().bits,true);
            size_t start = 0;
            for (unsigned first = 0; first < current.vertices; first += width) {
                auto wave = request.run_wave(current,first,width,start);
                if (current.vertices-first <= width) {
                    if (start != current.selected.size()) throw ps5::gpu::Error{"stale_counter_draw",first};
                    return Evaluation{first/width+1,std::move(wave)};
                }
            }
            throw ps5::gpu::Error{"invalid_counter_draw",program.packet};
        });
    }
};
}
