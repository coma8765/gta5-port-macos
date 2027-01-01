#pragma once

#include "scoped_chain_compute.hpp"
#include "scoped_chain_arguments.hpp"
#include "scoped_graphics.hpp"
#include "scoped_gpu_failure.hpp"

#include <algorithm>
#include <map>

namespace ps5::runtime::live_profile {

// The resolver retains each parent and verifies the terminal jump. Never
// flatten discontiguous guest addresses or let labels alias a command page.
// The caller gathers draw inputs before creating the journal, then validates
// the flip before publishing any of the staged work.
template<class Wait = std::nullptr_t>
inline ScopedGraphicsResult stage_scoped_chain(const gpu::SubmissionCapture& capture,
        const ScopedCommandChain& chain, ScopedWriteSet& journal, auto&& clock_ticks, auto&& draw,
        Wait render_wait = nullptr, const ScopedChainCompute* compute = nullptr,
        ScopedWaveCache* wave_cache = nullptr, bool draw_seen = false) {
    const auto terminal = std::span<const uint32_t>(capture.commands.words);
    auto words = terminal;
    const gpu::WordBuffer* parent_segment = nullptr;
    auto trace = [&](unsigned line) {
        const auto segment = parent_segment ? std::span<const uint32_t>(parent_segment->words) : terminal;
        const size_t index = parent_segment ? parent_segment - chain.parents.data() : 0;
        const size_t offset = segment.empty() ? 0 : words.data() - segment.data();
        trace_gpu_failure(capture.sequence, chain.continuation, parent_segment != nullptr, index,
                          segment, offset, "scoped_chain_sync.hpp", line);
    };
    auto require = [&](bool valid, unsigned line = __builtin_LINE()) {
        if (!valid) {
            trace(line);
            throw std::runtime_error("unsupported_scoped_submission");
        }
    };
    auto join = [](uint32_t lo, uint32_t hi) { return lo | (uint64_t(hi) << 32); };
    require(capture.origin == gpu::Origin::live && capture.queue_id == 1 && capture.sequence &&
            !chain.parents.empty());
    ScopedGraphicsResult result;
    std::vector<SyncStep> effects;
    std::map<uint64_t, uint32_t> labels;

    // AnyPS5 7251c7a8 Execution/src/Pm4.cpp Validate, DecodeLabelWrite
    // and DecodeWait. Only synchronous graphics barriers are handled.
    // No pending GPU work can survive across the synchronous draw callback.
    auto synchronization = [&](std::span<const uint32_t> p, bool parent) -> size_t {
        if (p[0] == 0xc0004600) {
            require(p.size() >= 2 && (p[1] == 0x407 || p[1] == 0x40f || p[1] == 0x410 ||
                                      p[1] == 0x2c || p[1] == 0x2e));
            return 2;
        }
        if (p[0] == 0xc0004200) {
            require(p.size() >= 2 && !p[1]); // PFP_SYNC_ME
            return 2;
        }
        if (p[0] == 0xc0065800) {
            // ACQUIRE_MEM addresses and lengths are in 256-byte blocks.
            // On the graphics queue both cache actions (bits 25 and 26)
            // order synchronous work without authorizing any memory access.
            constexpr uint32_t graphics_controls = (1u << 31) | (1u << 25) | (1u << 26);
            require(p.size() >= 8 && !(p[1] & ~graphics_controls) && p[3] <= 0xff && p[5] <= 0xff &&
                    p[6] <= 0xffff && !(p[7] & ~0x3dfffu));
            require(join(p[2], p[3]) <= (1ull << 40) - join(p[4], p[5]));
            ++result.sync.acquires;
            return 8;
        }
        if (parent) return 0;
        if (p[0] == 0xc0064900) {
            require(p.size() >= 8);
            const auto action = p[1] & ~0x06000000u;
            const auto select = p[2] >> 29;
            const auto address = join(p[3], p[4]);
            require((action == 0x528 || action == 0x52b || action == 0x52d || action == 0x514 || action == 0x30e528) &&
                    !(p[2] & ~0xe0010000u) && select >= 1 && select <= 3 && !p[7] &&
                    address && address < (1ull << 48) && address % (select == 1 ? 4 : 8) == 0);
            const auto mask = select == 1 ? uint64_t(UINT32_MAX) : UINT64_MAX;
            if (select == 1) labels[address] = p[5];
            effects.push_back({SyncStep::release, 0, 8, address, join(p[5], p[6]), mask, select == 3});
            ++result.sync.releases;
            return 8;
        }
        if (p[0] == 0xc0027904) {
            // Only a tagged equality wait on a preceding dword release can
            // be proven satisfied without polling other guest threads.
            require(p.size() >= 14 && p[1] == 0x342 && p[2] == (0xc8010000u | p[7]) &&
                    p[3] == p[6] && p[4] == 0xc0053c00 && (p[5] & ~0x06000000u) == 0x13 &&
                    p[7] <= 0xffff && !(p[6] & 3) && p[9] && p[10] == 0x19 &&
                    p[11] == 0xc0017904 && p[12] == 0x342 && p[13] == 0xc8000000);
            const auto label = labels.find(join(p[6], p[7]));
            if (label == labels.end() || (label->second & p[9]) != p[8]) {
                trace(__LINE__);
                throw std::runtime_error("unsatisfied_scoped_wait");
            }
            ++result.sync.waits;
            return 14;
        }
        return 0;
    };

    for (const auto& range : chain.consumed) journal.protect_image(range.address, range.bytes);
    uint64_t inherited_base{};
    gpu::DrawState inherited_indices;
    std::optional<uint32_t> inherited_offset;
    for (const auto& parent : chain.parents) {
        parent_segment = &parent;
        words = parent.words;
        require(words.size() >= 4 && words[words.size() - 4] == 0xc0023f00);
        journal.protect_parent(parent);
        words = words.first(words.size() - 4);
        while (!words.empty()) {
            if (words.front()==0xc0017900) {
                require(words.size()>=3 && words[1]==0x24a);
                inherited_offset=words[2];
                words=words.subspan(3);
                continue;
            }
            if (chain_index_setup(words.front())) {
                const size_t n=2+((words.front()>>16)&0x3fff);
                require(n<=words.size());
                update_chain_indices(inherited_indices,words.first(n),require);
                words=words.subspan(n);
                continue;
            }
            if (words.front() == 0xc0021100) {
                require(words.size() >= 4);
                inherited_base = chain_argument_base(words.first(4),require);
                words = words.subspan(4);
                continue;
            }
            const auto n = synchronization(words, true);
            require(n != 0);
            words = words.subspan(n);
        }
    }
    parent_segment = nullptr;
    words = terminal;
    auto barriers = [&] {
        while (!words.empty()) {
            const auto n = synchronization(words, false);
            if (!n) break;
            words = words.subspan(n);
        }
    };
    barriers();
    const size_t before_compute = effects.size();
    if (compute) {
        const auto at = compute->dispatch.offset;
        require(terminal.size() - words.size() == compute->first && at >= compute->first &&
                at <= terminal.size() && terminal.size() - at >= 9 &&
                compute->capture.commands == capture.commands && terminal[at+5] == 0xc0021018);
        words = terminal.subspan(at + 5);
        // A later wait must be proven by a new release after the dispatch.
        labels.clear();
    }
    std::span<const uint32_t> wait;
    if (!words.empty() && words[0] == 0xc0021018) {
        require(words.size() >= 4 && words[1] && !words[3]);
        if constexpr (std::is_same_v<Wait, std::nullptr_t>) require(false);
        wait = words.first(4);
        ++result.sync.waits;
        words = words.subspan(4);
        barriers();
    }
    struct Draw { size_t before; std::span<const uint32_t> packets; };
    std::vector<Draw> draws;
    const auto* middle = compute && compute->interleaved ? &*compute->interleaved : nullptr;
    size_t after_draws = 0, before_middle = 0;
    // AnyPS5 7251c7a8 Pm4.cpp Validate and Execute, plain NOP.
    // Only the zero-filled form emitted by scoped_nop can pad a REWIND.
    auto plain_nop = [](uint32_t h) { return (h & 0xc000ffffu) == 0xc0001000u; };
    while (!words.empty() && words.front() != 0xc004105c && !plain_nop(words.front()) &&
           words.front() != 0xc0005900) {
        if (middle && terminal.size() - words.size() == middle->first) {
            const auto at = middle->dispatch.offset;
            require(!draws.empty() && at > middle->first && at <= terminal.size() &&
                    terminal.size() - at >= 5 && terminal[at] == 0xc0031500);
            after_draws = draws.size();
            before_middle = effects.size();
            words = terminal.subspan(at+5);
            labels.clear();
            barriers();
            continue;
        }
        const auto start = words;
        while (!words.empty() && !chain_draw_length(words.front())) {
            const auto h = words.front();
            const size_t n = 2 + ((h >> 16) & 0x3fff);
            require(n <= words.size() && (h == 0xc0036300 || h == 0xc0036400 || h == 0xc0039f00 ||
                    h == 0xc0002f00 || h == 0xc0021100 || chain_index_setup(h) || ((h >> 30) == 3 && n >= 3 &&
                    ((h & 0xffff) == 0x7600 || (h & 0xffff) == 0x7900))));
            words = words.subspan(n);
        }
        require(!words.empty() && draws.size() < 64);
        const size_t length = chain_draw_length(words.front());
        require(words.size() >= length);
        if (length == 3) require(words[1] && words[2] == 2);
        else if (length == 6) validate_chain_direct(words.first(length),require);
        else validate_chain_indirect(words.first(length),require);
        words = words.subspan(length);
        draws.push_back({effects.size(), start.first(start.size() - words.size())});
        barriers();
    }
    if (middle) require(after_draws && after_draws < draws.size());
    if (draws.empty()) {
        require(!inherited_base && !inherited_offset && !inherited_indices.base &&
                !inherited_indices.capacity && !inherited_indices.type);
        // AnyPS5 Submission.cpp copyLink parks at REWIND even before the
        // first draw. A released jump can lead straight to another
        // REWIND. Such a relay has only jumps in its parents and the
        // exact six-word tail checked below, without even NOP padding.
        const bool relay = chain.continuation && terminal.size() == 6 &&
            std::ranges::all_of(chain.parents, [](const auto& p) { return p.words.size() == 4; });
        require((chain.continuation && draw_seen) ||
                (chain.rewind && !compute && !result.sync.waits && (!effects.empty() || relay)));
    }
    if (chain.rewind) {
        while (words.size() > 6 && plain_nop(words.front())) {
            const auto h = words.front();
            const size_t n = h == 0xffff1000 ? 1 : 2 + ((h >> 16) & 0x3fff);
            require(n <= words.size()-6 &&
                    std::ranges::all_of(words.subspan(1,n-1),[](auto w) { return !w; }));
            words = words.subspan(n);
        }
        require(words.size() == 6 && words[0] == 0xc0005900 && !(words[1] & 0x7fffffffu) &&
                words[2] == 0xc0023f00 && (words[5] & 0xcff00000u) == 0x0f300000u &&
                chain.rewind == capture.commands.address + (capture.commands.words.size()-6)*4);
    } else {
        require(words.size() >= 6 && words[0] == 0xc004105c && words[1] && words[3] == 1);
        result.handle = words[1];
        result.index = words[2];
        result.argument = join(words[4], words[5]);
        words = words.subspan(6);
        const auto before_flip = effects.size();
        barriers();
        require(words.empty() && effects.size() > before_flip);
    }

    // Do not reserve a render target for a rejected synchronization prefix.
    if constexpr (!std::is_same_v<Wait, std::nullptr_t>) {
        if (!wait.empty()) {
            try { render_wait(wait[1], wait[2]); }
            catch (...) { words = wait; trace(__LINE__); throw; }
        }
    }
    auto stage = [&](const SyncStep& step) {
        const auto value = step.timestamp ? uint64_t(clock_ticks()) : step.value;
        const auto bytes = std::bit_cast<std::array<uint8_t, 8>>(value);
        journal.stage(step.address, std::span(bytes).first(step.mask == UINT32_MAX ? 4 : 8));
    };
    size_t next = 0;
    if (compute) {
        while (next < before_compute) stage(effects[next++]);
        words = terminal.subspan(compute->dispatch.offset);
        try { stage_chain_dispatch(compute->capture, compute->dispatch, compute->program, journal, wave_cache); }
        catch (...) { trace(__LINE__); throw; }
    }
    for (size_t i = 0; i < draws.size(); ++i) {
        if (middle && i == after_draws) {
            while (next < before_middle) stage(effects[next++]);
            words = terminal.subspan(middle->dispatch.offset);
            try {
                journal.stage_between_releases(effects,[&] {
                    stage_chain_dispatch(compute->capture, middle->dispatch, middle->program, journal, wave_cache);
                });
            } catch (...) { trace(__LINE__); throw; }
        }
        const auto& item = draws[i];
        while (next < item.before) stage(effects[next++]);
        words = item.packets;
        try {
            draw(ChainDrawPackets{item.packets,inherited_base,inherited_indices,inherited_offset,
                                  i < after_draws}, journal, result.handle, result.index);
            inherited_offset.reset();
            inherited_indices = {};
            inherited_base = 0; // later terminal SET_BASE writes take precedence
        } catch (const ScopedDrawFailure& error) {
            trace_gpu_failure(capture.sequence, chain.continuation, false, 0, terminal,
                              item.packets.data() - terminal.data() + error.offset,
                              "scoped_chain_draw.hpp", error.line);
            throw;
        } catch (...) {
            trace(__LINE__);
            throw;
        }
    }
    while (next < effects.size()) stage(effects[next++]);
    return result;
}

} // namespace ps5::runtime::live_profile
