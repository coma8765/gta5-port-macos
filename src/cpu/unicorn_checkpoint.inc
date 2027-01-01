// Included in unicorn.cpp after CheckedEngine. Never persist a uc_context:
// it contains private translator state and references to host resources.
void CheckedEngine::checkpoint_state(ps5::checkpoint::Archive& ar) {
    if (executing || retirement_depth || retire || gpu_failure || ticket || prior_ticket || retained)
        throw std::runtime_error("unsupported_checkpoint_engine_state");
    transfer_state(ar, false);
}

#ifdef PS5_ARM_NATIVE_HEADER
[[noreturn]] static void refuse_allocation(const char* reason) {
    std::fprintf(stderr, "checkpoint_native_allocation cause=%s\n", reason);
    throw std::runtime_error("checkpoint_native_allocation");
}

std::vector<uint8_t> CheckedEngine::validate_native_layout() const {
    std::vector<uint8_t> backing;
    uint64_t previous{}, allocation_end{};
    uc_mem_region* raw{};
    uint32_t n{};
    check(uc_mem_regions(engine.get(), &raw, &n));
    std::unique_ptr<uc_mem_region, decltype(&uc_free)> owned(raw, uc_free);
    std::span regions(raw, n);
    std::ranges::sort(regions, {}, &uc_mem_region::begin);
    size_t index{};
    for (const auto& [end, m] : checked.mappings) {
        // Partial tails are checked-only, backed by one padded UC page.
        const auto rights = m.gpu == CheckedMemory::gpu_only ? FexMemory::gpu_only : m.flags;
        FexMemory::CheckpointRegion region{m.start, end};
        if (!is_tail(m.start, end))
            region = shared_memory->checkpoint_region(m.start, end, rights);
        if (region.refusal) refuse_allocation(region.refusal);
        const bool continuation = m.start != region.start;
        if (continuation != (previous < allocation_end) ||
            (continuation && (previous != m.start || allocation_end != region.end)))
            refuse_allocation("partial");
        if ((continuation || end != region.end) && !m.checkpoint_split_data(end))
            refuse_allocation("split_grants");
        backing.push_back(continuation ? 2 : m.device != nullptr);
        previous = end;
        allocation_end = region.end;
        if (m.device) continue;
        const auto prot = (m.flags & 4) >> 2 | (m.flags & 2) | (m.flags & 1) << 2;
        if (index == n || regions[index].begin != m.start ||
            regions[index].end != ((end - 1) | 4095ull) || regions[index].perms != prot)
            throw std::runtime_error("checkpoint_native_layout");
        ++index;
    }
    if (previous != allocation_end) refuse_allocation("partial");
    if (index != n) throw std::runtime_error("checkpoint_native_layout");
    return backing;
}
#endif

void CheckedEngine::transfer_state(ps5::checkpoint::Archive& ar, bool native_owner) {
    const bool load = ar.loading();
    // Native backing byte: 0 independent, 1 device, 2 continues the
    // previous allocation. Existing 0/1 archives keep their wire image.
    std::vector<uint8_t> backing;
#ifdef PS5_FEXCORE
    // Neither format can represent aliased views.
    if (!native_owner && shared_memory && shared_memory->has_gpu_aliases())
        throw std::runtime_error("unsupported_checkpoint_engine_state");
#endif
#ifdef PS5_ARM_NATIVE_HEADER
    if (native_owner) {
        if (auto reason = shared_memory ? shared_memory->checkpoint_hazard() : nullptr)
            refuse_allocation(reason);
        if (executing || retirement_depth || retire || gpu_failure || ticket || prior_ticket ||
            retained || uma_reads || !fenced.empty() || !shared_memory)
            throw std::runtime_error("checkpoint_native_busy");
        if (!load) backing = validate_native_layout();
        spill_resident();
    }
#endif
    if (load && began_execution()) throw std::runtime_error("checkpoint_requires_fresh_engine");
    auto version = uc_version(nullptr, nullptr);
#ifdef PS5_FEXCORE
    if (!native_owner && shared_memory) {
        if (shared_memory->has_gpu_fences() || uma_reads || !fenced.empty())
            throw std::runtime_error("unsupported_checkpoint_engine_state");
#ifdef PS5_ARM_OWNER
        if (use_hosts || admitted || preparation_started || fence_host)
            throw std::runtime_error("unsupported_checkpoint_backend");
#endif
        // The built-in ARM64 instruction helpers and block cache only
        // accelerate the checked reference path. Never persist host state.
        if (!worker || !worker->native() || !blocks || !executor || !executor->primary_execution())
            throw std::runtime_error("unsupported_checkpoint_backend");
        spill_resident();
        if (!executor->checkpoint_ready()) throw std::runtime_error("unsupported_checkpoint_backend");
        // Keep the original Unicorn wire image and reject cross-backend loads.
        version ^= 0x80000000u;
    } else
#endif
    if (!native_owner && (worker || blocks)) throw std::runtime_error("unsupported_checkpoint_engine_state");
    auto backend = version;
    // Keep the original single-tail field. All partial ranges are also
    // serialized below and must match the fresh loader's exact boundaries.
    const uint64_t tail_end = tails.empty() ? 0 : tails.begin()->second.end;
    auto tail = tail_end;
    auto executed = began_execution();
    ar(backend, tail, executed);
    if (backend != version || tail != tail_end)
        throw std::runtime_error("checkpoint_cpu_mismatch");

    // Restore over the loader's original mappings. New mappings may only
    // supply data or guard pages. Reapply data protection through the same
    // checked path used by the guest, including splits of image segments.
    auto& layout = checked.mappings;
    uint64_t count = layout.size();
    ar(count);
    if (count > ar.mapping_count_limit()) throw std::runtime_error("checkpoint_mapping_count");
    struct Range { CheckedMemory::Mapping mapping; uint64_t end; bool device; };
    struct Chunk { uint64_t start, size; const uint8_t* data; bool executable; };
    std::vector<Range> ranges;
    std::vector<Chunk> chunks;
    auto cursor = layout.begin();
    std::vector<uint8_t> block(65536);
    static constexpr std::array<uint8_t, 65536> zeros{};
    uint64_t previous{};
    auto budget = ar.mapping_budget(native_owner);
    for (uint64_t i = 0; i < count; ++i) {
        uint64_t end{};
        CheckedMemory::Mapping m{};
        if (!load) {
            end = cursor->first;
            m = cursor->second;
            ++cursor;
        }
        ar(m.start, end, m.flags, m.gpu);
        bool device = m.device != nullptr;
        if (native_owner) {
            uint8_t tag = load ? 0 : backing[i];
            ar(tag);
            if (tag > 2 || (tag == 2 && (!i || previous != m.start || backing[i-1] == 1)))
                throw std::runtime_error("checkpoint_native_backing");
            if (load) backing.push_back(tag);
            device = tag == 1;
            if ((device && m.gpu != CheckedMemory::gpu_only) ||
                (m.gpu && ((m.start | end) % 16384)))
                throw std::runtime_error("checkpoint_native_backing");
        }
        if (m.start < previous || end <= m.start ||
            m.start % 4096 || (end % 4096 && !is_tail(m.start, end)) || m.flags > 7 ||
            m.gpu > CheckedMemory::gpu_only || (m.gpu == CheckedMemory::gpu_read_only && m.flags != 6) ||
            (m.gpu == CheckedMemory::gpu_only && m.flags != 0))
            throw std::runtime_error("checkpoint_mapping_range");
        previous = end;
        budget.map(end - m.start);
        // No new ranges have been installed yet. Never infer freshness from
        // permissions or a zero marker alone. Native map and map_gpu_only
        // use anonymous zero pages or Arena::claim (clears dirty slots).
        const auto first = load && native_owner ? layout.upper_bound(m.start) : layout.end();
        const bool fresh = load && native_owner && (first == layout.end() || first->second.start >= end);
        if (load) ranges.push_back({m, end, device});
        for (auto pos = m.start; pos < end;) {
            const auto size = std::min<uint64_t>(block.size(), end - pos);
            bool present{};
            if (!load) {
                checked.transfer<false>(engine.get(), pos, block.data(), size);
                present = std::memcmp(block.data(), zeros.data(), size) != 0;
            }
            ar(present);
            if (present) budget.store(size);
            if (load) {
                if (present || !fresh || (m.flags & 1))
                    chunks.push_back({pos, size, present ? ar.take(size) : zeros.data(), bool(m.flags & 1)});
            } else if (present) ar.bytes(block.data(), size);
            pos += size;
        }
    }
    if (load) {
        // Unicorn rebuilds its address-space view on each map. Batch only
        // contiguous, equally protected, fresh data ranges. Keep the original
        // guest boundaries in CheckedMemory for access and protection checks.
        for (size_t i = 0; i < ranges.size();) {
            ar.poll();
            auto& [m, end, device] = ranges[i];
            const auto first = layout.upper_bound(m.start);
            if (native_owner && i + 1 < ranges.size() && backing[i+1] == 2) {
                size_t j = i + 1;
                while (j < ranges.size() && backing[j] == 2) ++j;
                const auto stop = ranges[j-1].end;
                for (auto k = i; k < j; ++k) {
                    const auto& part = ranges[k];
                    if (!part.mapping.checkpoint_split_data(part.end))
                        throw std::runtime_error("checkpoint_native_backing");
                }
                if (first == layout.end() || first->second.start >= stop)
                    map(m.start, stop - m.start, 6);
                else if (first->second.start != m.start || first->first != stop || first->second.flags != 6)
                    throw std::runtime_error("checkpoint_layout_mismatch");
                i = j;
                continue;
            }
            if (first != layout.end() && first->second.start < end) {
                // Legacy checkpoints encode GPU rights only. Preserve any
                // loader-provided device backing without changing native tags.
                if (!native_owner && m.gpu == CheckedMemory::gpu_only)
                    device = checked.device_page(m.start);
                ++i;
                continue;
            }
            if (m.flags != 0 && m.flags != 4 && m.flags != 6)
                throw std::runtime_error("checkpoint_unexpected_mapping");
#ifdef PS5_FEXCORE
            // Fresh checked FEX device fragments each need a separate
            // allocation. Native archives explicitly encode the backing.
            if (!native_owner && shared_memory && m.gpu == CheckedMemory::gpu_only)
                device = true;
#endif
            size_t j = i + 1;
            while (!native_owner && !device && j < ranges.size() && ranges[j].mapping.start == ranges[j - 1].end &&
                   ranges[j].mapping.flags == m.flags &&
                   (ranges[j].mapping.gpu == CheckedMemory::gpu_only) == (m.gpu == CheckedMemory::gpu_only) &&
                   (first == layout.end() || ranges[j].end <= first->second.start)) ++j;
            // Restore GPU-only pages as fresh data before revoking R/W.
            // Existing guard pages must never qualify for protect_pages.
            const auto flags = m.gpu == CheckedMemory::gpu_only ? 6u : m.flags;
            if (device) map_gpu_only(m.start, end - m.start);
            else map(m.start, ranges[j - 1].end - m.start, flags);
            if (j > i + 1) {
                layout.erase(ranges[j - 1].end);
                for (auto k = i; k < j; ++k) {
                    const auto& [part, stop, ignored] = ranges[k];
                    checked.record(part.start, stop - part.start, flags);
                }
            }
            i = j;
        }
        for (const auto& [m, end, device] : ranges) {
            ar.poll();
            if (m.gpu && !device) protect_pages(m.start, end - m.start, m.flags, m.gpu);
        }
        if (layout.size() != count) throw std::runtime_error("checkpoint_layout_mismatch");
        for (const auto& [m, end, device] : ranges) {
            ar.poll();
            auto found = layout.find(end);
            if (found == layout.end() || found->second.start != m.start ||
                found->second.flags != m.flags || found->second.gpu != m.gpu ||
                bool(found->second.device) != device)
                throw std::runtime_error("checkpoint_layout_mismatch");
        }
#ifdef PS5_ARM_NATIVE_HEADER
        if (native_owner) {
            if (validate_native_layout() != backing)
                throw std::runtime_error("checkpoint_native_backing");
            checked.clear_grants();
            executor->invalidate_jump_pages();
            check(uc_ctl_flush_tlb(engine.get()));
        }
#endif
        for (const auto& [pos, size, data, executable] : chunks) {
            ar.poll();
            if (executable) {
                // Never replace loader code or trap stubs from a checkpoint.
                check(uc_mem_read(engine.get(), pos, block.data(), size));
                if (std::memcmp(data, block.data(), size))
                    throw std::runtime_error("checkpoint_code_mismatch");
            }
        }
        for (const auto& chunk : chunks) {
            ar.poll();
            if (chunk.executable) continue;
            // The loader may have initialized mutable bytes. Clear them if
            // needed without dirtying every page of a sparse startup heap.
            if (native_owner && chunk.data == zeros.data()) {
                checked.transfer<false>(engine.get(), chunk.start, block.data(), chunk.size);
                if (!std::memcmp(block.data(), zeros.data(), chunk.size)) continue;
            }
            checked.transfer<true>(engine.get(), chunk.start, chunk.data, chunk.size);
        }
        checked.invalidate_text();
        check(uc_ctl_flush_tb(engine.get()));
    }

    spill_resident();
    uint64_t total = threads.size();
    ar(total);
    if (!total || total > 65 || total < threads.size())
        throw std::runtime_error("checkpoint_thread_count");
    while (threads.size() < total) create({});
    for (auto& thread : threads) {
        ar(thread.service_stop, thread.at_service);
        if (native_owner && ((thread.service_stop && !checked.immutable_text(engine.get(), thread.service_stop)) ||
            (thread.at_service && !thread.service_stop)))
            throw std::runtime_error("checkpoint_native_service");
        auto transfer = [&](int id, size_t width) {
            alignas(32) std::array<uint8_t, 32> value{};
            if (!load) check(uc_context_reg_read(thread.saved.get(), id, value.data()));
            ar.bytes(value.data(), width);
            if (load) check(uc_context_reg_write(thread.saved.get(), id, value.data()));
        };
        for (auto id : {UC_X86_REG_RIP, UC_X86_REG_RFLAGS, UC_X86_REG_RAX, UC_X86_REG_RBX,
                        UC_X86_REG_RCX, UC_X86_REG_RDX, UC_X86_REG_RSP, UC_X86_REG_RBP,
                        UC_X86_REG_RSI, UC_X86_REG_RDI, UC_X86_REG_FS_BASE, UC_X86_REG_GS_BASE,
                        UC_X86_REG_FIP, UC_X86_REG_FDP})
            transfer(id, 8);
        for (int i = 0; i < 8; ++i) transfer(UC_X86_REG_R8 + i, 8);
        for (int i = 0; i < 16; ++i) transfer(UC_X86_REG_YMM0 + i, 32);
        transfer(UC_X86_REG_MXCSR, 4);
        for (int i = 0; i < 8; ++i) transfer(UC_X86_REG_FP0 + i, 10);
        for (auto id : {UC_X86_REG_FPCW, UC_X86_REG_FPSW, UC_X86_REG_FPTAG,
                        UC_X86_REG_FCS, UC_X86_REG_FDS, UC_X86_REG_FOP})
            transfer(id, 2);
#ifdef PS5_NATIVE_SCOPED_RET
        if (native_owner) {
            // Preserve an unconsumed offer, never its host generation. A
            // protection change can invalidate it even with identical code.
            uint64_t caller = thread.service_epoch == shared_memory->text_epoch() ? thread.caller : 0;
            ar(caller);
            if (caller) {
                uint64_t rip{}, rsp{};
                check(uc_context_reg_read(thread.saved.get(), UC_X86_REG_RIP, &rip));
                check(uc_context_reg_read(thread.saved.get(), UC_X86_REG_RSP, &rsp));
                auto pc = thread.resumed_service, stack = thread.service_rsp;
                ar(pc, stack);
                const auto* trap = pc ? checked.immutable_text(engine.get(), pc - 1) : nullptr;
                if (!trap || *trap != 0xcc || pc != rip || stack != rsp ||
                    !checked.immutable_exec_range(caller, 1))
                    throw std::runtime_error("checkpoint_scoped_return");
                if (load) {
                    // The scheduled host must still check the live C3, stack
                    // word, caller mapping, budget and deadline at dispatch.
                    thread.resumed_service = pc;
                    thread.service_rsp = stack;
                    thread.service_epoch = shared_memory->text_epoch();
                    thread.caller = caller;
                }
            }
        }
#endif
    }
    if (load && executed) mark_started();
}
