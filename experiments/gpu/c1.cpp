#include "gpu/commands.hpp"

#include <array>
#include <iostream>
#include <sstream>

using namespace ps5::gpu;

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
    std::vector<std::array<uint8_t, 4>> data(mapped);
    std::vector<Snapshot> memory;
    for (Word i = 0; i < mapped; ++i) {
        const auto addr = read<Address>();
        if (addr & 3) throw Error{"invalid_mapping", i, addr};
        const auto value = read<Word>();
        for (unsigned j = 0; j < 4; ++j) data[i][j] = uint8_t(value >> (8*j));
        memory.push_back({addr, data[i]});
    }
    const std::array code{read<Word>(), read<Word>()};
    const auto stream = inspect({words, memory}, RegisterTables::c1_uc_only);
    std::ostringstream out;
    out << R"({"schema_version":1,"track":"gpu","status":"pass","reason":"ok","last_stage":"decoded","packets":[)";
    for (const auto& packet : stream) {
        const auto& [offset, op, w, address, pairs, first] = packet;
        if (offset) out << ',';
        out << R"({"offset":)" << offset << R"(,"opcode":)" << op;
        if (op == 0x64) {
            out << R"(,"address":)" << address << R"(,"pairs":[)";
            for (std::size_t i = 0; i < pairs.size(); ++i)
                out << (i ? "," : "") << pairs[i];
            out << ']';
        } else if (op == 0x76) {
            out << R"(,"first_register":)" << first << R"(,"value":)" << w[1];
        } else if (op == 0x2d) {
            out << R"(,"count":)" << w[0];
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
