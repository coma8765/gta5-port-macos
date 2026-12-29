#pragma once

#include "scoped_compute.hpp"
#include "scoped_image_copy.hpp"
#include "scoped_r16_upload.hpp"

namespace ps5::runtime::live_profile {
// The structural plan owns dispatch boundaries. Fold registers once so
// each operation uses the LO/HI pair active at its own command offset.
struct ScopedIndexedWork {
    struct Launch {
        ScopedDispatchState state;
        std::optional<ScopedCopyShader> copy;
        std::optional<BlockMove> move{};
        bool volume{};
    };
    std::vector<Launch> launches;
    std::vector<gpu::Snapshot> memory;
    // Enforce both the aggregate block-move traffic limit and the
    // capacity remaining alongside earlier retained copy destinations.
    size_t next{}, budget = 8u << 20, move_budget = 8u << 20;

    // Like the journal, borrow only the same paused inventory. Scalar
    // instructions use exact operand-sized inputs, even in a merged view.
    const gpu::SubmissionCapture* frame{};
    std::optional<gpu::SubmissionCapture> scalar_inputs;

    void stage(cpu::Engine& engine, const services::ScopedMap& mappings,
               const gpu::SubmissionCapture& capture, ScopedWriteSet& journal, size_t offset) {
        if (frame && frame != &capture) throw std::runtime_error("mismatched_indexed_inventory");
        if (next >= launches.size() || launches[next].state.offset != offset)
            throw std::runtime_error("incomplete_indexed_work");
        const auto& launch = launches[next];
        if (launch.copy) stage_image_copy(engine, mappings, journal, *launch.copy, memory, budget);
        else if (launch.volume) {
            try {
                const auto& state=launch.state;
                const gpu::Float4Buffer table(std::span(state.user).subspan<12,4>(),3);
                std::array<uint32_t,12> cb{};
                const auto input=journal.volume_input({table.address(),table.size_bytes()});
                std::memcpy(cb.data(),input.data(),sizeof(cb));
                const auto plan=plan_scoped_r16_upload(capture.commands.words,state,cb);
                const auto source=journal.volume_input(plan.source);
                const auto target=plan.target;
                const auto initial=journal.capture_chain_surface(target.address,target.bytes);
                std::vector<uint8_t> result(initial.begin(),initial.end());
                metal_r16_upload(offset,plan,source,result);
                journal.stage_owned_chain_surface(target.address,std::move(result));
            } catch (...) { journal.discard(); throw; }
        }
        else if (launch.move) {
            try {
                const auto& op=*launch.move;
                if (op.bytes>budget || op.bytes>move_budget || op.buffers[2].bytes>op.bytes) throw gpu::Error{"block_move_budget",offset};
                for (const auto& r : op.buffers)
                    if (!mappings.owns_virtual(r.address,r.bytes))
                        throw gpu::Error{"unmapped_block_move_buffer",offset,r.address,r.bytes,"resource"};
                const auto [lookup,src,dst,uniform]=op.buffers;
                std::array<uint32_t,4> cb{};
                std::vector<uint32_t> table(lookup.bytes/4);
                auto read=[&](auto r, auto& values) {
                    journal.read_ordered_image(r.address,{reinterpret_cast<uint8_t*>(values.data()),r.bytes});
                };
                read(uniform,cb);
                read(lookup,table);
                std::vector<uint8_t> source(src.bytes), before(dst.bytes);
                journal.read_ordered_image(src.address,source);
                journal.read_wave_range(dst.address,before,true);
                auto result=before;
                metal_block_move(offset,op.lanes,cb,table,source,result);
                journal.stage_record_buffer(dst.address,before,result);
                // The synchronous encoder has consumed the table, constants
                // and source. Only the full destination stays in the journal.
                move_budget-=op.bytes;
                budget-=dst.bytes;
            } catch (...) { journal.discard(); throw; }
        }
        else stage_scoped_compute(scalar_inputs ? *scalar_inputs : capture, launch.state, journal);
        ++next;
    }
};

namespace scoped_detail {
inline ScopedIndexedWork prepare_indexed_work(const gpu::SubmissionCapture& capture,
        const IndexedLiveInventory* inventory, std::span<const size_t> offsets, auto&& verify) {
    std::vector<services::Shader::ProgramPair> programs;
    auto remember = [&](auto pair) {
        programs.push_back(pair);
        return std::array<uint32_t,scoped_extra_words>{};
    };
    auto states = inventory ? capture_indexed_compute(*inventory,offsets,remember)
                            : capture_indexed_compute(capture,offsets,remember);
    ScopedIndexedWork work;
    using Source = IndexedOperand::Source;
    auto operand = [&](uint64_t address, size_t bytes, Source source) {
        if (!inventory->operands().contains({address,bytes,source}))
            throw gpu::Error{"missing_indexed_compute_operand",0,address,bytes,"resource"};
        return gpu::resource_range(address,bytes,inventory->memory());
    };
    if (inventory) work.frame = &capture;
    gpu::SubmissionCapture kernel;
    size_t copies = 0;
    for (size_t i = 0; i < states.size(); ++i) {
        auto& state = states[i];
        const auto& pair = programs[i];
        if (state.resource2 == copy_resource2) {
            if (++copies > 32) throw std::runtime_error("scoped_copy_work_limit");
            if (!inventory) {
                if (copies == 1)
                    for (const auto& r : capture.resources) work.memory.push_back({r.address,r.bytes});
                work.launches.push_back({state,bind_scoped_copy(capture,state,pair,verify)});
                continue;
            }
            const auto program = verify(pair);
            if (!program) throw std::runtime_error("unverified_scoped_copy_shader");
            operand(program->record.header,program->sizes.header,Source::shader_header);
            const auto code = operand(program->record.code,program->sizes.code,Source::shader_code);
            // The shared copy verifier expects one complete registered
            // allocation. Do not treat diagnostic overflow as a short prefix.
            if (copies == 1) {
                const auto views = inventory->memory();
                work.memory.assign(views.begin(),views.end());
                kernel.commands = capture.commands;
                kernel.resources.resize(1);
            }
            auto& allocation = kernel.resources.front();
            allocation.address = program->record.code;
            allocation.bytes.assign(code.begin(),code.end());
            const auto copy = bind_scoped_copy(kernel,state,pair,[&](auto) { return program; });
            operand(copy.constants,48,Source::mapping);
            operand(copy.destination,32,Source::mapping);
            work.launches.push_back({state,copy});
            continue;
        }
        const auto program = verify(pair);
        if (!program || pair[0] != 0x20c)
            throw std::runtime_error("unverified_indexed_compute");
        const auto entry = (uint64_t(pair[3] & 255) << 40) | (uint64_t(pair[1]) << 8);
        const auto offset = entry - program->record.code;
        if (inventory) operand(program->record.header,program->sizes.header,Source::shader_header);
        const auto bytes = inventory ? operand(program->record.code,program->sizes.code,Source::shader_code)
                                     : scoped_input(capture,program->record.code,program->sizes.code);
        if (offset > bytes.size() || bytes.size() - offset < 15 * sizeof(uint32_t))
            throw std::runtime_error("invalid_indexed_compute_entry");
        if (state.resource2==block_move_resource2) {
            if (program->record.type || pair[3]>255)
                throw gpu::Error{"invalid_block_move_program",state.offset};
            const auto move=bind_block_move(capture.commands.words,state,bytes.subspan(offset));
            work.launches.push_back({state,{},move});
            continue;
        }
        std::array<uint32_t, scoped_extra_words> prefix{};
        std::memcpy(prefix.data(), bytes.data() + offset, std::min<size_t>(bytes.size() - offset, sizeof(prefix)));
        const auto kind = decode_scoped_extra(prefix);
        if (kind==ScopedExtraKernel::volume && state.resource2==0xba0) {
            // Full tables and an immediate direct bank must have been
            // proved by the shared planner and register reducer.
            if (program->record.type || pair[3]>255 || state.offset<23 ||
                leading_grid(std::span(capture.commands.words).subspan(state.offset-23))!=23 ||
                bytes.size()-offset<sizeof(prefix))
                throw gpu::Error{"invalid_r16_upload_program",state.offset};
            state.code=prefix;
            work.launches.push_back({state,{},{},true});
            continue;
        }
        if (kind != ScopedExtraKernel::buffer_x && kind != ScopedExtraKernel::buffer_xyzw &&
            !decode_scoped_image_store(prefix))
            throw std::runtime_error("unsupported_indexed_compute");
        if (inventory) {
            const auto range = decode_scoped_image_store(prefix) ? scoped_image_store_input(prefix,state.user)
                                                                  : scoped_extra_input(prefix,state.user);
            if (!range) throw std::runtime_error("unsupported_indexed_compute");
            const auto data = operand(range->address,range->bytes,Source::mapping);
            if (!work.scalar_inputs) work.scalar_inputs.emplace().commands = capture.commands;
            work.scalar_inputs->resources.push_back({range->address,{data.begin(),data.end()}});
        }
        state.code = prefix;
        work.launches.push_back({state,{}});
    }
    return work;
}
}

inline ScopedIndexedWork capture_indexed_work(const gpu::SubmissionCapture& capture,
        std::span<const size_t> offsets, auto&& verify) {
    return scoped_detail::prepare_indexed_work(capture,nullptr,offsets,verify);
}

// Keep the inventory alive through the last stage and journal commit.
// Pass inventory.diagnostic() to stage, and construct the journal from inventory.
inline ScopedIndexedWork capture_indexed_work(const IndexedLiveInventory& inventory,
        std::span<const size_t> offsets, auto&& verify) {
    return scoped_detail::prepare_indexed_work(inventory.diagnostic(),&inventory,offsets,verify);
}
inline ScopedIndexedWork capture_indexed_work(const IndexedLiveInventory&&,
        std::span<const size_t>, auto&&) = delete;
}
