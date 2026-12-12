#include "decode.hpp"

#include <array>
#include <iostream>
#include <sstream>

using namespace gpu;

namespace {
template<typename T> T read() {
    T value;
    if (!(std::cin >> value)) throw Error{"invalid_input", 0};
    return value;
}

// The JSON adapter supplies a bounded word stream, a sparse address map and
// one independent two-word shader sample. Never pad an absent word.
void decode() {
    const auto count = read<Word>();
    const auto mapped = read<Word>();
    if (!count || count > 65536 || mapped > 65536) throw Error{"invalid_count", 0};
    std::vector<Word> words(count);
    for (auto& w : words) w = read<Word>();
    Snapshot memory;
    for (Word i = 0; i < mapped; ++i) {
        const auto addr = read<Address>();
        if ((addr & 3) || !memory.emplace(addr, read<Word>()).second)
            throw Error{"invalid_mapping", i, addr};
    }
    const std::array code{read<Word>(), read<Word>()};
    const auto stream = packets(words);
    std::ostringstream out;
    out << R"({"schema_version":1,"track":"gpu","status":"pass","reason":"ok","last_stage":"decoded","packets":[)";
    for (const auto& packet : stream) {
        const auto [offset, op, w] = packet;
        if (offset) out << ',';
        out << R"({"offset":)" << offset << R"(,"opcode":)" << op;
        if (op == 0x64) {
            const auto table = lookup(packet, memory);
            out << R"(,"address":)" << table.address << R"(,"pairs":[)";
            for (std::size_t i = 0; i < table.pairs.size(); ++i)
                out << (i ? "," : "") << table.pairs[i];
            out << ']';
        } else if (op == 0x76) {
            if (w.size() < 2 || w[0] >= 0x400 || w.size() - 1 > 0x400 - w[0])
                throw Error{"unsupported_sh_range", offset};
            out << R"(,"first_register":)" << 0x2c00 + w[0] << R"(,"value":)" << w[1];
        } else if (op == 0x2d) {
            if (w.size() != 2) throw Error{"invalid_draw", offset};
            out << R"(,"count":)" << w[0];
        } else if (op == 0x49 && w.size() != 7) {
            throw Error{"invalid_release", offset};
        }
        out << '}';
    }
    const auto move = literal_move(code);
    out << R"(],"shader":{"op":"V_MOV_B32","vdst":)" << move.vdst
        << R"(,"literal":)" << move.literal << "}}\n";
    std::cout << out.str();
}
} // namespace

int main() {
    try {
        decode();
    } catch (const Error& e) {
        std::cout << R"({"schema_version":1,"track":"gpu","status":"fail","last_stage":"input","reason":")"
                  << e.reason << R"(","offset":)" << e.offset << R"(,"address":)" << e.address
                  << R"(,"bytes":)" << e.bytes << "}\n";
        return 1;
    }
}
