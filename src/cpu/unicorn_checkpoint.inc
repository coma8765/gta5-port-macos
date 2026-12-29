// Included in unicorn.cpp after CheckedEngine. Never persist a uc_context:
// it contains private translator state and references to host resources.
void CheckedEngine::checkpoint_state(ps5::checkpoint::Archive& ar) {
    if (executing || retirement_depth || retire || gpu_failure || ticket || prior_ticket || retained)
        throw std::runtime_error("unsupported_checkpoint_engine_state");
    const bool load = ar.loading();
    if (load && began_execution()) throw std::runtime_error("checkpoint_requires_fresh_engine");
    auto version = uc_version(nullptr, nullptr);
#ifdef PS5_FEXCORE
    if (shared_memory) {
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
    if (worker || blocks) throw std::runtime_error("unsupported_checkpoint_engine_state");
    auto backend = version;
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
    struct Range { CheckedMemory::Mapping mapping; uint64_t end; };
    struct Chunk { uint64_t start, size; const uint8_t* data; bool executable; };
    std::vector<Range> ranges;
    std::vector<Chunk> chunks;
    auto cursor = layout.begin();
    std::vector<uint8_t> block(65536);
    static constexpr std::array<uint8_t, 65536> zeros{};
    uint64_t previous{}, budget = ar.mapping_limit();
    for (uint64_t i = 0; i < count; ++i) {
        uint64_t end{};
        CheckedMemory::Mapping m{};
        if (!load) {
            end = cursor->first;
            m = cursor->second;
            ++cursor;
        }
        ar(m.start, end, m.flags, m.gpu);
        if (m.start < previous || end <= m.start || end - m.start > budget ||
            m.start % 4096 || (end % 4096 && end != tail) || m.flags > 7 ||
            m.gpu > CheckedMemory::gpu_only || (m.gpu == CheckedMemory::gpu_read_only && m.flags != 6) ||
            (m.gpu == CheckedMemory::gpu_only && m.flags != 0))
            throw std::runtime_error("checkpoint_mapping_range");
        previous = end;
        budget -= end - m.start;
        if (load) ranges.push_back({m, end});
        for (auto pos = m.start; pos < end;) {
            const auto size = std::min<uint64_t>(block.size(), end - pos);
            bool present{};
            if (!load) {
                // Some GPU-only allocations have no Unicorn mapping. The
                // privileged transfer reads the exact backing after quiescence.
                checked.transfer<false>(engine.get(), pos, block.data(), size);
                present = std::memcmp(block.data(), zeros.data(), size) != 0;
            }
            ar(present);
            if (load) chunks.push_back({pos, size, present ? ar.take(size) : zeros.data(), bool(m.flags & 1)});
            else if (present) ar.bytes(block.data(), size);
            pos += size;
        }
    }
    if (load) {
        // Unicorn rebuilds its address-space view on each map. Batch only
        // contiguous, equally protected, fresh data ranges. Keep the original
        // guest boundaries in CheckedMemory for access and protection checks.
        for (size_t i = 0; i < ranges.size();) {
            const auto& [m, end] = ranges[i];
            const auto first = layout.upper_bound(m.start);
            if (first != layout.end() && first->second.start < end) {
                ++i;
                continue;
            }
            if (m.flags != 0 && m.flags != 4 && m.flags != 6)
                throw std::runtime_error("checkpoint_unexpected_mapping");
#ifdef PS5_FEXCORE
            if (shared_memory && m.gpu == CheckedMemory::gpu_only) {
                // Keep fresh device ranges off the CPU map. Reconstruct the
                // individual surviving fragments, never their original hole.
                map_gpu_only(m.start, end - m.start);
                ++i;
                continue;
            }
#endif
            size_t j = i + 1;
            while (j < ranges.size() && ranges[j].mapping.start == ranges[j - 1].end &&
                   ranges[j].mapping.flags == m.flags &&
                   (ranges[j].mapping.gpu == CheckedMemory::gpu_only) == (m.gpu == CheckedMemory::gpu_only) &&
                   (first == layout.end() || ranges[j].end <= first->second.start)) ++j;
            // Restore GPU-only pages as fresh data before revoking R/W.
            // Existing guard pages must never qualify for protect_pages.
            const auto flags = m.gpu == CheckedMemory::gpu_only ? 6u : m.flags;
            map(m.start, ranges[j - 1].end - m.start, flags);
            if (j > i + 1) {
                layout.erase(ranges[j - 1].end);
                for (auto k = i; k < j; ++k) {
                    const auto& [part, stop] = ranges[k];
                    checked.record(part.start, stop - part.start, flags);
                }
            }
            i = j;
        }
        for (const auto& [m, end] : ranges)
            if (m.gpu && !(m.gpu == CheckedMemory::gpu_only && checked.device_page(m.start)))
                protect_pages(m.start, end - m.start, m.flags, m.gpu);
        if (layout.size() != count) throw std::runtime_error("checkpoint_layout_mismatch");
        for (const auto& [m, end] : ranges) {
            auto found = layout.find(end);
            if (found == layout.end() || found->second.start != m.start ||
                found->second.flags != m.flags || found->second.gpu != m.gpu)
                throw std::runtime_error("checkpoint_layout_mismatch");
        }
        for (const auto& [pos, size, data, executable] : chunks) {
            if (executable) {
                // Never replace loader code or trap stubs from a checkpoint.
                check(uc_mem_read(engine.get(), pos, block.data(), size));
                if (std::memcmp(data, block.data(), size))
                    throw std::runtime_error("checkpoint_code_mismatch");
            } else checked.transfer<true>(engine.get(), pos, data, size);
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
    }
    if (load && executed) mark_started();
}
