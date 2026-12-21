#pragma once
#include "scoped_record.hpp"
#include "scoped_packets.hpp"

namespace ps5::runtime::live_profile {
inline ScopedContextWords scoped_event_words(const cpu::Registers& args) {
    const auto packet = scoped_event_packet(args);
    ScopedContextWords plan{};
    std::copy_n(packet.words.begin(), packet.size, plan.words.begin());
    plan.groups[0] = plan.size = packet.size;
    return plan;
}

struct ScopedEventOp : ScopedContextOp {
    void begin(const cpu::Registers& args) {
        ScopedContextOp::begin(args.rdi, scoped_event_words(args));
    }
};
}
