#pragma once
#include "gpu/commands.hpp"

#include <iomanip>
#include <ostream>
#include <string_view>

namespace ps5::gpu {
inline void diagnostic_fields(std::ostream& out, const Error& e) {
    const std::string_view stage = e.stage ? e.stage : "capture";
    out << R"(,"reason":)" << std::quoted(e.reason)
        << R"(,"stage":)" << std::quoted(stage)
        << R"(,"offset":)" << e.offset;
    if (stage == "packet" || stage == "vertex" || stage == "fragment")
        out << R"(,"word_offset":)" << e.offset;
    if (e.word_address) out << R"(,"word_address":)" << *e.word_address;
    if (e.operation) {
        out << R"(,"operation":)" << *e.operation;
        // stale_fence points at the payload, not the release header.
        if (stage == "packet" && std::string_view(e.reason) != "stale_fence"
            && (*e.operation >> 30) == 3)
            out << R"(,"packet_opcode":)" << ((*e.operation >> 8) & 255);
    }
    if (e.address || e.bytes)
        out << R"(,"address":)" << e.address << R"(,"bytes":)" << e.bytes;
}
}
