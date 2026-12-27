#pragma once
#include "gpu/graphics_sync.hpp"
#include "gpu/indexed_limits.hpp"
#include "gpu/indexed_segments.hpp"
#include "gpu/indexed_surface.hpp"
#include "scoped_indexed_plan.hpp"
#include "../gpu/indexed_clear.hpp"

#include <map>
#include <set>
#include <tuple>

namespace ps5::runtime::live_profile {
// Routing hint for a complete tiled IMAGE_STORE launch before the wait.
// Only the reducer, bound kernel and journal can authorize its effects.
inline bool preclear_indexed_display(std::span<const uint32_t> words) {
    bool clear = false, wait = false, draw = false, fresh_shader = false;
    while (!words.empty()) {
        const auto h = words.front();
        const size_t n = h == 0x80000000 ? 1 : 2 + ((h >> 16) & 0x3fff);
        if (n > words.size() || h == 0xc00c3f00 || h == 0xc0031500 || h == 0xc0012d00) return false;
        if (h == 0xc00c7600 && words[1] == 0x240 && words.size() > n && words[n] == 0xc0031500) {
            // Twelve user words, dispatch, CS_PARTIAL_FLUSH and global acquire.
            // A one-group store can be a single texel, with no whole-image authority.
            if (clear || wait || words.size() < n + 15 || words[5] != 0xd1b00f2e) return false;
            const auto dispatch = words.subspan(n,5);
            if (!dispatch[1] || !dispatch[2] || (dispatch[1] == 1 && dispatch[2] == 1) ||
                dispatch[3] != 1 || dispatch[4] != 0x41) return false;
            try {
                (void)gpu::indexed_clear_extent(words.subspan<2,8>());
                // Match the reducer's launch rule for the additional writeback
                // bit. An indirect SH list must immediately precede the user bank.
                const auto sync = gpu::decode_graphics_sync(words.subspan(n+5,10),0,fresh_shader);
                if (sync.size() != 2 || sync[0].kind != gpu::SyncStep::event || sync[0].value != 0x407 ||
                    sync[1].kind != gpu::SyncStep::acquire || !gpu::graphics_scratch_acquire(sync[1].value))
                    return false;
            } catch (const gpu::Error&) { return false; }
              catch (const std::runtime_error&) { return false; }
            clear = true;
            words = words.subspan(n+15);
            continue;
        }
        fresh_shader = h == 0xc0036300 && (words[1] || words[2]) && words[4];
        if (h == 0xc0021018) {
            if (wait || !clear) return false;
            wait = true;
        }
        if (h == 0xc0033500) {
            if (!wait) return false;
            draw = true;
        }
        if (h == 0xc004105c) return draw;
        words = words.subspan(n);
    }
    return false;
}

// The caller owns the surface registration, shader proofs and ordered rendering.
// Keep the guest paused until the journal has committed and the caller can flip.
inline ScopedSyncResult commit_scoped_chain(cpu::Engine& engine, const services::ScopedMap& mappings,
        const services::ScopedVm& vm, ScopedQueueRegisters& registers,
        const gpu::SubmissionCapture& capture, const gpu::IndexedSegments& plan,
        std::span<const gpu::Resource> writes, const std::set<gpu::Address>& programs,
        uint64_t descriptor, auto&& clock_ticks,
        uint64_t display_address) {
    using gpu::Address;
    using gpu::Word;
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("invalid_scoped_indexed_chain");
    };
    require(capture.origin == gpu::Origin::live && capture.queue_id == 1 &&
            capture.vertex.words.empty() && capture.fragment.words.empty() &&
            capture.resources.size() <= 4096 && !programs.empty());
    gpu::SubmissionCapture base{capture.origin,capture.queue_id,capture.sequence,capture.submit_pc,
                                capture.commands,{},{},{}};
    gpu::validate_submission(base);

    // A child DCB can itself be a resource in the extended capture. Reserve
    // each allocation in its entirety, including skipped suffixes and padding.
    std::map<Address,size_t> extents;
    auto reserve = [&](Address a, size_t n) {
        gpu::check_resource_range(a,n);
        auto next = extents.lower_bound(a);
        require(a && (next == extents.end() || a+n <= next->first) &&
                (next == extents.begin() || a-std::prev(next)->first >= std::prev(next)->second));
        extents.emplace_hint(next,a,n);
    };
    reserve(descriptor,16);
    reserve(base.commands.address,base.commands.words.size()*4);
    std::vector<gpu::Snapshot> memory;
    gpu::IndexedSnapshotBudget snapshot;
    for (const auto& r : capture.resources) {
        require(snapshot.charge(r.bytes.size()));
        reserve(r.address,r.bytes.size());
        memory.push_back({r.address,r.bytes});
    }
    const auto checked = gpu::plan_indexed_segments({base.commands.words,memory},base.commands.address);
    // The clear, offscreen batch and display pass can all be inline.
    // Classify from the independently reduced queue before claiming outputs.
    const bool direct = checked.segments.size() == 1 &&
        std::ranges::none_of(checked.segments.front().queue.steps, [](const auto& step) {
            return std::holds_alternative<gpu::GridStep>(step);
        });
    const bool preclear = checked.segments.size() == 1 && !direct &&
                          preclear_indexed_display(base.commands.words);
    const bool display_only = direct || preclear;
    require(writes.size() == (direct ? 2 : 3) && checked.segments.size() == plan.segments.size() &&
            !checked.existing_display && !plan.existing_display &&
            checked.wait && plan.wait && checked.flip && plan.flip &&
            (display_only || checked.before_flip) && bool(checked.before_flip) == bool(plan.before_flip) &&
            checked.draws >= (display_only ? 1u : 2u) && checked.draws == plan.draws);
    auto wait = [](const auto& w) { return std::tie(w.offset,w.handle,w.index); };
    auto flip = [](const auto& f) { return std::tie(f.offset,f.handle,f.buffer,f.mode,f.argument); };
    auto guard = [](const auto& g) { return std::tie(g.predicate,g.child,g.count); };
    require(wait(*checked.wait) == wait(*plan.wait) && flip(*checked.flip) == flip(*plan.flip) &&
            (!checked.before_flip || guard(*checked.before_flip) == guard(*plan.before_flip)));

    // Only whole captured resources can be outputs, child commands or
    // external labels. A role cannot overlap a second role, even exactly.
    std::set<Address> reserved;
    auto claim = [&](Address a, size_t n) {
        auto it = extents.find(a);
        require(it != extents.end() && it->second == n && reserved.insert(a).second);
        return gpu::resource_range(a,n,memory);
    };
    if (checked.before_flip) {
        const auto& jump = *checked.before_flip;
        const auto predicate = claim(jump.predicate,8);
        require(std::ranges::all_of(predicate, [](uint8_t b) { return !b; }));
        const auto child = claim(jump.child,jump.count*4);
        std::vector<Word> guarded(jump.count);
        std::memcpy(guarded.data(),child.data(),child.size());
        validate_scoped_jump_child(guarded);
    }
    auto same_state = [&](const auto& lhs, const auto& rhs) {
        for (Word bank : {0x2c00u,0xa000u,0xc000u})
            for (Word reg = bank; reg < bank+0x400; ++reg)
                require(gpu::register_value(lhs,reg) == gpu::register_value(rhs,reg));
    };
    auto packet = [](const auto& p) {
        return std::tie(p.draw_offset,p.next_offset,p.base,p.address,p.capacity,p.first,p.count,p.width,p.bytes,p.instances,p.automatic);
    };
    auto sync = [](const auto& s) {
        return std::tie(s.kind,s.offset,s.length,s.address,s.value,s.mask,s.timestamp,s.interrupt);
    };
    auto grid = [](const auto& g) { return std::tie(g.offset,g.x,g.y,g.z,g.control); };
    auto segment = [](const auto& s) { return std::tie(s.address,s.offset,s.words,s.consumed); };
    std::vector<gpu::BufferRange> inputs;
    auto next = registers;
    ScopedSyncResult result;
    std::optional<gpu::TiledSurface> color;
    std::optional<gpu::IndexedTiledBgraTarget> display;
    bool acquired = false;
    size_t draws = 0;
    std::set<Address> labels;
    for (size_t j = 0; j < checked.segments.size(); ++j) {
        const auto& s = checked.segments[j];
        const auto& other = plan.segments[j];
        require(segment(s) == segment(other) && s.queue.steps.size() == other.queue.steps.size());
        std::vector<Word> storage;
        std::span<const Word> words = base.commands.words;
        if (j) {
            const auto data = claim(s.address,s.words*4);
            require(mappings.owns_virtual(s.address,data.size()) && engine.gpu_readable(s.address,data.size()));
            storage.resize(s.words);
            std::memcpy(storage.data(),data.data(),data.size());
            words = storage;
        }
        // SH writes after the last draw still affect the next submission.
        for (const auto& p : gpu::inspect({words.first(s.consumed),memory},gpu::RegisterTables::indexed)) {
            if (!p.pairs.empty()) inputs.push_back({p.address,p.pairs.size()*4});
            if (p.opcode == 0x63)
                for (size_t i = 0; i < p.pairs.size(); i+=2)
                    (void)next.update(p.pairs[i],std::span(&p.pairs[i+1],1));
            if (p.opcode == 0x76)
                for (size_t i = 1; i < p.payload.size(); ++i)
                    (void)next.update(p.payload[0]+i-1,p.payload.subspan(i,1));
        }
        for (size_t i = 0; i < s.queue.steps.size(); ++i) {
            const auto& step = s.queue.steps[i];
            const auto& supplied = other.queue.steps[i];
            require(step.index() == supplied.index());
            if (auto* effect = std::get_if<SyncStep>(&step)) {
                require(sync(*effect) == sync(std::get<SyncStep>(supplied)));
                switch (effect->kind) {
                case SyncStep::dma: ++result.dma; break;
                case SyncStep::release:
                    if (effect->mask == UINT64_MAX && effect->address && labels.insert(effect->address).second)
                        claim(effect->address,8);
                    ++result.releases;
                    result.interrupt |= effect->interrupt;
                    break;
                case SyncStep::wait: ++result.waits; break;
                case SyncStep::acquire:
                    if (gpu::graphics_scratch_acquire(effect->value)) acquired = true;
                    ++result.acquires;
                    break;
                case SyncStep::event: case SyncStep::nop: break;
                default: require(false);
                }
            } else if (const auto* launch = std::get_if<gpu::GridStep>(&step)) {
                const auto& expected = std::get<gpu::GridStep>(supplied);
                require(!direct && !j && !color && grid(*launch) == grid(expected));
                same_state(launch->registers,expected.registers);
                // Reprove the full tiled kernel, descriptor and dispatch shape.
                auto sh = [&](Word reg) {
                    const auto w = gpu::register_value(launch->registers,reg);
                    require(w.has_value());
                    return *w;
                };
                require(sh(0x2e43) == 0xd1b00f2e);
                const auto clear = gpu::indexed_clear(capture,*launch,memory);
                if (preclear) {
                    require(launch->offset < checked.wait->offset && !draws);
                    const auto bound = gpu::bind_indexed_program(capture.resources,*launch);
                    require(programs.contains(bound.header_address) && programs.contains(bound.code_address));
                    // No offscreen draw supersedes this write. Only accept the
                    // exact bytes recomputed from the paused input snapshots.
                    const auto output = std::ranges::find(writes,clear.address,&gpu::Resource::address);
                    require(output != writes.end() && output->bytes == clear.bytes);
                }
                color = gpu::rgba_tiles(clear.address,launch->x*8,launch->y*8);
                require(color->size == clear.bytes.size());
                claim(color->address,color->size);
                inputs.push_back({sh(0x2e48) | (Address(sh(0x2e49)&65535)<<32),16});
                acquired = false;
            } else {
                const auto& draw = std::get<gpu::IndexedDrawStep>(step);
                const auto& expected = std::get<gpu::IndexedDrawStep>(supplied);
                require(!draw.indices.automatic && (direct || color) && packet(draw.indices) == packet(expected.indices));
                same_state(draw.registers,expected.registers);
                inputs.push_back({draw.indices.address,size_t(draw.indices.bytes)});
                const auto target = gpu::indexed_tiled_bgra_target_from_cx([&](Word reg) {
                    return gpu::register_value(draw.registers,0xa000+reg);
                });
                const auto offset = s.offset+draw.indices.draw_offset;
                ++draws;
                if (!display_only && draws < checked.draws) {
                    require((draws > 1 || acquired) && offset < checked.wait->offset &&
                            target.color == *color && !target.cmask);
                } else {
                    require(offset > checked.wait->offset && offset < checked.flip->offset &&
                            target.cmask && target.color.address == display_address);
                    if (display) {
                        // One uninterrupted terminal batch. A global acquire
                        // would require a separate display resource version.
                        require(display_only && !acquired && target.color == display->color &&
                                target.cmask == display->cmask && target.cmask_bytes == display->cmask_bytes);
                    } else {
                        require(direct || acquired);
                        claim(display_address,target.color.size);
                        const auto mask = claim(target.cmask,target.cmask_bytes);
                        require(std::ranges::all_of(mask, [](uint8_t b) { return b == 0; }) ||
                                std::ranges::all_of(mask, [](uint8_t b) { return b == 255; }));
                        display = target;
                    }
                }
                acquired = false;
            }
        }
    }
    require((direct || color) && display && result.interrupt);
    for (auto address : programs)
        require(std::ranges::find(memory,address,&gpu::Snapshot::address) != memory.end() &&
                !reserved.contains(address));
    for (const auto& [a,n] : inputs) {
        gpu::resource_range(a,n,memory);
        const auto it = extents.upper_bound(a);
        require(it != extents.begin() && !reserved.contains(std::prev(it)->first));
    }

    ScopedWriteSet journal(engine,mappings,base,descriptor,&vm);
    auto stage_output = [&](Address address, size_t bytes, auto stage) {
        const auto it = std::ranges::find(writes,address,&gpu::Resource::address);
        require(it != writes.end() && it->bytes.size() == bytes);
        stage(address,it->bytes);
    };
    // Each call stages only the final version of that attachment. Timestamp
    // and interrupt releases stay in the original cross-segment issue order.
    draws = 0;
    for (const auto& s : checked.segments) {
        size_t nop = 0;
        for (const auto& step : s.queue.steps) {
            if (preclear && std::holds_alternative<gpu::GridStep>(step)) {
                stage_output(color->address,color->size,[&](Address a,const auto& b) { journal.stage_dense_image(a,b); });
            } else if (std::holds_alternative<gpu::IndexedDrawStep>(step)) {
                ++draws;
                if (!preclear && color && draws == checked.draws-1)
                    stage_output(color->address,color->size,[&](Address a,const auto& b) { journal.stage_offscreen(a,b); });
                if (draws == checked.draws) {
                    stage_output(display_address,display->color.size,[&](Address a,const auto& b) { journal.stage_attachment(a,b); });
                    stage_output(display->cmask,display->cmask_bytes,[&](Address a,const auto& b) {
                        require(std::ranges::all_of(b, [](uint8_t v) { return v == 255; }));
                        journal.stage(a,b);
                    });
                }
            } else if (const auto* e = std::get_if<SyncStep>(&step)) {
                if (e->kind == SyncStep::nop) nop = e->offset;
                else if (e->kind == SyncStep::dma || (e->kind == SyncStep::release && e->mask == UINT32_MAX)) {
                    // The reducer proved this physical NOP at a packet boundary.
                    // Child buffers are disjoint snapshots in the root journal.
                    const Address payload = s.address + (nop+1)*4;
                    require(e->address >= payload && e->address < payload+36 && !(e->address%4));
                    if (!s.offset) journal.stage_scratch(nop,e->address,Word(e->value));
                    else journal.stage(e->address,std::bit_cast<std::array<uint8_t,4>>(Word(e->value)));
                } else if (e->kind == SyncStep::release && e->address) {
                    const Address value = e->timestamp ? clock_ticks() : e->value;
                    journal.stage(e->address,std::bit_cast<std::array<uint8_t,8>>(value));
                }
            }
        }
    }
    std::array<uint8_t,65536> block;
    for (const auto& [address,data] : memory)
        for (size_t off = 0; off < data.size(); off += block.size()) {
            const auto part = std::span(block).first(std::min(block.size(),data.size()-off));
            if (engine.memory().read(address+off,part) != cpu::CopyResult::ok ||
                std::memcmp(part.data(),data.data()+off,part.size()))
                throw std::runtime_error("stale_scoped_chain_snapshot");
        }
    journal.commit();
    registers = next;
    return result;
}
}
