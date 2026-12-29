#pragma once
#include "scoped_copy_plan.hpp"
#include "scoped_register_sync.hpp"

namespace ps5::runtime::live_profile {
// Choose the decoder from packet boundaries, never by attempting publication
// and retrying a failed executor. Every decoder still validates its payloads.
enum class ScopedQueueWork { releases, registers, sync, register_sync, copy, indexed, automatic, initial, chain, compute_dispatch };

inline ScopedQueueWork scoped_queue_work(const gpu::SubmissionCapture& capture, bool fresh) {
    using Work = ScopedQueueWork;
    auto words = std::span(capture.commands.words);
    // Ordered frames use WRITE_DATA and two acquires around their NOP
    // label. Walk individual packets instead of skipping a scoped barrier.
    const size_t flip = !words.empty() && words.front() == 0xc0001200 ? 2 : 0;
    const bool ordered = capture.queue_id == 1 && words.size() >= flip + 6 &&
                         words[flip] == 0xc004105c && words[flip+2] != UINT32_MAX;
    bool automatic = false, direct = false;
    size_t sync_words = 0;
    bool sync = true, releases = !words.empty(), display = false, indexed = false;
    while (!words.empty()) {
        const auto h = words.front();
        const auto barrier = scoped_graphics_sync_words(words);
        if (!sync_words) sync_words = barrier;
        const size_t packet = h == 0xffff1000 || h >> 30 == 2 ? 1 : 2 + ((h >> 16) & 0x3fff);
        const size_t n = !ordered && barrier ? barrier : packet;
        if (n > words.size()) throw std::runtime_error("unsupported_scoped_submission");
        if (h == 0xc0023f00) return Work::chain;
        releases &= h == 0xc0064900 && words[2] != 0x42000000;
        if (h == 0xc004105c && words[2] != UINT32_MAX) display = true;
        direct |= h == 0xc0031500;
        automatic |= h == 0xc0012d00;
        indexed |= h == 0xc0033500 || h == 0xc0042700;
        sync &= sync_words >= n || h == 0xc004105c;
        sync_words = sync_words >= n ? sync_words - n : 0;
        words = words.subspan(n);
    }
    if (releases) return Work::releases;
    if (ordered && automatic && !indexed) return Work::automatic;
    if (direct && capture.queue_id != 1) return Work::compute_dispatch;
    if (sync || capture.queue_id != 1) return Work::sync;
    if (ScopedQueueRegisters::matches(capture)) return Work::registers;
    if (matches_scoped_register_sync(capture)) return Work::register_sync;
    if (matches_scoped_copy(capture)) return Work::copy;
    return fresh && display && !indexed ? Work::initial : Work::indexed;
}
}
