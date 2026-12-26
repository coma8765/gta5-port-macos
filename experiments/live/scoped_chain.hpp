#pragma once

#include "gpu/submission.hpp"
#include "services/scoped_map.hpp"
#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace ps5::runtime::live_profile {
// Keep the real base of every segment. A synthetic contiguous command
// address would invalidate relative operands and write-alias checks.
struct ScopedCommandChain {
    std::vector<gpu::WordBuffer> parents;
    uint64_t rewind{};
    bool continuation{};
    std::vector<gpu::BufferRange> consumed;
};

// Only unpredicated terminal DCB chains. Leave other submissions (including
// predicated child buffers) with their existing executor. Caller is paused.
inline ScopedCommandChain resolve_scoped_chain(cpu::Engine& engine, const services::ScopedMap& mappings,
                                                gpu::SubmissionCapture& capture, uint64_t descriptor) {
    ScopedCommandChain chain;
    auto check = [](bool ok) {
        if (!ok) throw std::runtime_error("invalid_scoped_chain");
    };
    auto terminal = [&](const gpu::WordBuffer& segment) {
        const auto& words = segment.words;
        for (size_t i = 0; i < words.size();) {
            const auto h = words[i];
            if (h == 0xffff1000 || h >> 30 == 2) { ++i; continue; }
            const size_t n = 2 + ((h >> 16) & 0x3fff);
            if (h >> 30 != 3 || n > words.size() - i) {
                if (chain.parents.empty()) return false;
                throw std::runtime_error("invalid_scoped_chain");
            }
            // An unreleased REWIND parks the driver before the patchable
            // tail. Never speculatively fetch the mutable jump operand.
            if (h == 0xc0005900 && !chain.parents.empty()) {
                check(i + 6 == words.size() && !(words[i+1] & 0x7fffffffu) &&
                      words[i+2] == 0xc0023f00 && (words[i+5] & 0xcff00000u) == 0x0f300000u);
                chain.rewind = segment.address + i*4;
                return false;
            }
            if (h == 0xc0023f00) {
                check(i + n == words.size());
                return true;
            }
            i += n;
        }
        return false;
    };
    if (!terminal(capture.commands)) return chain;
    check(capture.origin == gpu::Origin::live && capture.queue_id == 1 &&
          descriptor && descriptor % 8 == 0 && descriptor <= UINT64_MAX - 16 &&
          capture.resources.empty() && capture.vertex.words.empty() && capture.fragment.words.empty());
    auto overlaps = [](uint64_t a, size_t n, uint64_t b, size_t m) {
        return a >= b ? a - b < m : b - a < n;
    };
    size_t remaining = gpu::max_submission_words;
    auto snapshot = [&](uint64_t at, size_t count) {
        check(at && !(at & 3) && count && count <= remaining);
        const size_t bytes = count * 4;
        check(at <= (uint64_t{1} << 48) - bytes && !overlaps(at, bytes, descriptor, 16) &&
              mappings.owns_virtual(at, bytes) && engine.gpu_readable(at, bytes));
        for (const auto& parent : chain.parents)
            check(!overlaps(at, bytes, parent.address, parent.words.size() * 4));
        remaining -= count;
        gpu::WordBuffer result{at, std::vector<uint32_t>(count)};
        engine.read(at, {reinterpret_cast<uint8_t*>(result.words.data()), bytes});
        return result;
    };
    auto current = snapshot(capture.commands.address, capture.commands.words.size());
    check(current == capture.commands);
    do {
        check(chain.parents.size() < 16);
        const auto* jump = current.words.data() + current.words.size() - 4;
        // WriteJump(false): valid DCB control, CHAIN=1, two cache policy bits.
        check((jump[3] & 0xcff00000u) == 0x0f300000u);
        const auto target = jump[1] | (uint64_t(jump[2]) << 32);
        const auto count = jump[3] & 0xfffffu;
        chain.parents.push_back(std::move(current));
        current = snapshot(target, count);
    } while (terminal(current));
    capture.commands = std::move(current);
    return chain;
}

// AnyPS5 Driver/Queues/Submission.cpp: the driver rereads the validity
// bit and the actual tail at release, not the placeholder from submission.
inline bool scoped_rewind_ready(cpu::Engine& engine, const services::ScopedMap& mappings,
                                const ScopedCommandChain& chain, const gpu::SubmissionCapture& capture) {
    auto check = [](bool ok) {
        if (!ok) throw std::runtime_error("invalid_scoped_rewind");
    };
    const auto& terminal = capture.commands;
    const size_t bytes = terminal.words.size() * 4;
    check(chain.rewind && bytes >= 24 && terminal.address <= UINT64_MAX - bytes &&
          chain.rewind == terminal.address + bytes - 24 && mappings.owns_virtual(terminal.address, bytes) &&
          engine.gpu_readable(terminal.address, bytes));
    std::array<uint32_t,6> tail;
    engine.read(chain.rewind, {reinterpret_cast<uint8_t*>(tail.data()), sizeof(tail)});
    check(tail[0] == 0xc0005900 && !(tail[1] & 0x7fffffffu));
    if (!tail[1]) return false;
    check(tail[2] == 0xc0023f00 && (tail[5] & 0xcff00000u) == 0x0f300000u);
    const auto target = tail[3] | (uint64_t(tail[4]) << 32);
    const size_t count = tail[5] & 0xfffff;
    check(target && !(target & 3) && count && count <= gpu::max_submission_words &&
          target <= (1ull << 48) - count*4 && mappings.owns_virtual(target, count*4) &&
          engine.gpu_readable(target, count*4));
    std::vector<uint8_t> prefix(bytes - 20);
    engine.read(terminal.address, prefix);
    check(!std::memcmp(prefix.data(), terminal.words.data(), prefix.size()));
    return true;
}

inline ScopedCommandChain resume_scoped_chain(cpu::Engine& engine, const services::ScopedMap& mappings,
        const ScopedCommandChain& chain, gpu::SubmissionCapture& capture, uint64_t descriptor) {
    if (!scoped_rewind_ready(engine, mappings, chain, capture))
        throw std::runtime_error("scoped_rewind_pending");
    auto next = capture;
    next.commands.address = chain.rewind + 8;
    next.commands.words.resize(4);
    engine.read(next.commands.address, {reinterpret_cast<uint8_t*>(next.commands.words.data()), 16});
    auto resolved = resolve_scoped_chain(engine, mappings, next, descriptor);
    resolved.continuation = true;
    resolved.consumed = chain.consumed;
    for (const auto& parent : chain.parents)
        resolved.consumed.push_back({parent.address, parent.words.size()*4});
    // Leave the final four words to the newly resolved parent.
    resolved.consumed.push_back({capture.commands.address, (capture.commands.words.size()-4)*4});
    auto remaining = gpu::max_submission_words;
    auto account = [&](size_t words) {
        if (words > remaining) throw std::runtime_error("scoped_rewind_limit");
        remaining -= words;
    };
    if (resolved.parents.empty() || resolved.consumed.size() + resolved.parents.size() > 32)
        throw std::runtime_error("scoped_rewind_limit");
    for (auto range : resolved.consumed) account(range.bytes / 4);
    auto check = [&](const gpu::WordBuffer& segment) {
        account(segment.words.size());
        for (auto range : resolved.consumed) {
            if (segment.address >= range.address ? segment.address-range.address < range.bytes :
                                                  range.address-segment.address < segment.words.size()*4)
                throw std::runtime_error("invalid_scoped_rewind");
        }
    };
    for (const auto& parent : resolved.parents) check(parent);
    check(next.commands);
    capture = std::move(next);
    return resolved;
}
}
