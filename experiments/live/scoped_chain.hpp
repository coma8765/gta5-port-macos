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
};

// Only unpredicated terminal DCB chains. Leave other submissions (including
// predicated child buffers) with their existing executor. Caller is paused.
inline ScopedCommandChain resolve_scoped_chain(cpu::Engine& engine, const services::ScopedMap& mappings,
                                                gpu::SubmissionCapture& capture, uint64_t descriptor) {
    ScopedCommandChain chain;
    auto check = [](bool ok) {
        if (!ok) throw std::runtime_error("invalid_scoped_chain");
    };
    auto terminal = [&](const std::vector<uint32_t>& words) {
        for (size_t i = 0; i < words.size();) {
            const auto h = words[i];
            if (h == 0xffff1000 || h >> 30 == 2) { ++i; continue; }
            const size_t n = 2 + ((h >> 16) & 0x3fff);
            if (h >> 30 != 3 || n > words.size() - i) {
                if (chain.parents.empty()) return false;
                throw std::runtime_error("invalid_scoped_chain");
            }
            if (h == 0xc0023f00) {
                check(i + n == words.size());
                return true;
            }
            i += n;
        }
        return false;
    };
    if (!terminal(capture.commands.words)) return chain;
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
    } while (terminal(current.words));
    capture.commands = std::move(current);
    return chain;
}
}
