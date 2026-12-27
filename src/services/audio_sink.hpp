#pragma once
#include "services/ngs2.hpp"

#include <algorithm>
#include <functional>
#include <span>

namespace ps5::services {
// Optional host output, borrowed only while the guest is paused. Room is in
// frames. Submit consumes or copies 48 kHz signed stereo PCM synchronously.
struct AudioSink {
    std::function<size_t()> room;
    std::function<void(std::span<const int16_t>)> submit;

    void pump(Ngs2& system, cpu::GuestMemory& memory, const DirectMemory& direct) const {
        if (!room || !submit) return;
        const auto grains = std::min<size_t>(16, room() / Ngs2::grain);
        for (size_t i = 0; i < grains; ++i)
            submit(system.render_audio(memory, direct));
    }
};
}
