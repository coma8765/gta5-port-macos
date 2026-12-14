#pragma once
#include <ps5/gpu.hpp>
#include <array>
#include <optional>
#include <vector>

namespace ps5::gpu {
using Word = uint32_t;
using Address = uint64_t;
struct Error {
    const char* reason;
    std::size_t offset;
    Address address = 0;
    std::size_t bytes = 0;
    const char* stage = nullptr;
    std::optional<Word> operation{};
    std::optional<std::size_t> draw_index{};
    Address submit_pc = 0;
    Word queue_id = 0;
    std::optional<Address> word_address{};

    // Keep the faulting resource range separate from the instruction location.
    void at_word(const char* where, std::span<const Word> words);
    void locate(Address commands, Address vertex, Address fragment);
};

// Ordered observations only. Uninterpreted packet payloads are opaque.
// Payloads borrow the submission words for the duration of inspection.
struct Packet {
    std::size_t offset;
    Word opcode;
    std::span<const Word> payload;
    Address address = 0;
    std::vector<Word> pairs;
    Word first_register = 0;
};
// The public C1 probe has snapshots for UC only. Leave CX/SH opaque
// there, while normal inspection requires every referenced register pair.
enum class RegisterTables { all, c1_uc_only };
std::vector<Packet> inspect(Submission input, RegisterTables tables = RegisterTables::all);

struct Move {
    Word vdst;
    Word literal;
};
Move literal_move(std::span<const Word> code);

// Synthetic fragment ABI: one V_MOV_B32 sets v0 to an RGB gain in [0, 1].
float fragment_gain(std::span<const Word> code);

// Original test protocol. No PS5 descriptors or synchronization semantics implied.
struct Triangle {
    Word clear_rgba;
    std::array<uint8_t, 16> texture; // 2x2, linear RGBA8
    bool source_over;
    Word count;
    Word fence;
    Address texture_address;
    std::size_t fence_offset; // release packet header, in words
};
Triangle decode_triangle(Submission input);
}
