#pragma once
#include <cstdint>
#include <span>
#include <stdexcept>
#if defined(__APPLE__) && defined(__aarch64__)
#include <arm_neon.h>
#include <dispatch/dispatch.h>
#endif

namespace ps5::runtime::live_profile {
// This observer reads the completed RGBA surface, including repeated flips.
// Ignore alpha, just as in the scalar verification loop.
inline size_t count_rgb(std::span<const uint8_t> rgba) {
    if (rgba.size() % 4) throw std::invalid_argument("invalid_live_rgba");
    size_t total = 0;
#if defined(__APPLE__) && defined(__aarch64__)
    if (rgba.size() >= 1u<<20 && rgba.size() <= UINT32_MAX) {
        constexpr size_t shards = 16;
        struct Job { const uint8_t* data; size_t blocks; size_t counts[shards]; };
        Job job{rgba.data(), rgba.size()/64, {}};
        dispatch_apply_f(shards, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0), &job,
            [](void* raw, size_t k) {
                auto& j = *static_cast<Job*>(raw);
                auto acc = vdupq_n_u32(0);
                const auto last = (k+1)*j.blocks/shards;
                for (auto i=k*j.blocks/shards; i<last; ++i) {
                    const auto p = vld4q_u32(reinterpret_cast<const uint32_t*>(j.data + i*64));
                    for (unsigned n=0; n<4; ++n)
                        acc = vsubq_u32(acc, vtstq_u32(p.val[n],vdupq_n_u32(0xffffff)));
                }
                j.counts[k]=vaddvq_u32(acc);
            });
        for (auto v : job.counts) total+=v;
        rgba=rgba.subspan(job.blocks*64);
    }
#endif
    for (size_t i=0; i<rgba.size(); i+=4) total += (rgba[i] | rgba[i+1] | rgba[i+2]) != 0;
    return total;
}
}
