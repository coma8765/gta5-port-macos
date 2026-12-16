#pragma once
#include <optional>

namespace ps5::runtime {
// Independent observations of the paused session, never dispatch inputs.
struct RestoreChecks {
    bool stream_restore{}, next{}, pending{};
    std::optional<bool> context, command_buffer;
    std::optional<bool> source, target, topology, wrapper;
};
}
