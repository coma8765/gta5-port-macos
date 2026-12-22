#include "services/scoped_wide.hpp"

using namespace ps5;
using namespace ps5::services;

namespace {
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 8192> bytes{};
    size_t reads{};
    cpu::CopyResult read(uint64_t addr, std::span<uint8_t> out) override {
        ++reads;
        if (!addr || addr > bytes.size() || out.size() > bytes.size() - (addr - 1)) return cpu::CopyResult::unmapped;
        for (size_t i = 0; i < out.size(); ++i) out[i] = bytes[addr - 1 + i];
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t, std::span<const uint8_t>) override {
        throw std::logic_error("unexpected guest write");
    }
};

// Generate an exact readable prefix without allocating a MiB on the stack.
struct ByteStream final : cpu::GuestMemory {
    uint64_t start{}, readable{}, terminator{}, reads{};
    cpu::CopyResult read(uint64_t addr, std::span<uint8_t> out) override {
        if (out.size() != 1 || reads > UINT64_MAX - start || addr != start + reads || reads > terminator)
            throw std::logic_error("invalid strlen access");
        const auto offset = reads++;
        if (offset >= readable) return cpu::CopyResult::protected_access;
        out[0] = offset == terminator ? 0 : 0xff;
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t, std::span<const uint8_t>) override {
        throw std::logic_error("unexpected strlen write");
    }
};

void rejects(std::string_view reason, auto call) {
    try {
        call();
    } catch (const std::runtime_error& e) {
        if (e.what() == reason) return;
        throw;
    }
    throw std::logic_error("unsupported wide operation accepted");
}
}

int main() {
    Memory memory;
    auto length = [&](uint64_t addr) { return scoped_wide("WkkeywLJcgU", memory, {.rdi = addr}); };
    // U+0100, a surrogate pair, ASCII and a terminator at the mapping edge.
    memory.bytes[8183] = 1;
    memory.bytes[8184] = 0x3d;
    memory.bytes[8185] = 0xd8;
    memory.bytes[8187] = 0xde;
    memory.bytes[8188] = 'x';
    if (length(8183) != 4 || memory.reads != 5 || length(8191) != 0)
        throw std::logic_error("wrong wide unit count");
    rejects("scoped_wcslen_read_denied", [&] { length(8192); });
    rejects("scoped_wcslen_read_denied", [&] { length(0); });
    rejects("scoped_wcslen_read_denied", [&] { length(UINT64_MAX); });
    memory.bytes.fill(1);
    rejects("scoped_wcslen_unterminated", [&] { length(1); });
    memory.bytes[8190] = memory.bytes[8191] = 0;
    if (length(1) != 4095) throw std::logic_error("rejected final terminator");

    auto narrow = [&](uint64_t addr) { return scoped_wide("j4ViWNHEgww", memory, {.rdi = addr}); };
    memory.bytes[8190] = 0xff;
    if (narrow(8191) != 1 || narrow(8192) != 0 || narrow(4097) != 4095)
        throw std::logic_error("wrong byte count");
    if (narrow(4096) != 4096 || narrow(1) != 8191)
        throw std::logic_error("rejected long byte string at mapping edge");
    memory.bytes.back() = 1;
    rejects("scoped_strlen_read_denied", [&] { narrow(8192); });
    rejects("scoped_strlen_read_denied", [&] { narrow(0); });
    rejects("scoped_strlen_read_denied", [&] { narrow(UINT64_MAX); });

    constexpr uint64_t budget = 1u << 20;
    ByteStream stream;
    auto scan = [&](uint64_t start, uint64_t readable, uint64_t terminator) {
        stream.start = start;
        stream.readable = readable;
        stream.terminator = terminator;
        stream.reads = 0;
        return scoped_wide("j4ViWNHEgww", stream, {.rdi=start});
    };
    if (scan(0x100000001, budget, budget - 1) != budget - 1 || stream.reads != budget)
        throw std::logic_error("rejected last in-budget byte terminator");
    rejects("scoped_strlen_unterminated", [&] { scan(1, budget + 1, budget); });
    if (stream.reads != budget) throw std::logic_error("wrong strlen budget");
    rejects("scoped_strlen_read_denied", [&] { scan(1, 4099, 4100); });
    if (stream.reads != 4100) throw std::logic_error("wrong strlen denial boundary");
    rejects("scoped_strlen_read_denied", [&] { scan(UINT64_MAX - 2, 4, 3); });
    if (stream.reads != 3) throw std::logic_error("strlen address wrapped");

    auto classify = [&](uint64_t c, uint64_t type) {
        return scoped_wide("CyXs2l-1kNA", memory, {.rdi = c, .rsi = type});
    };
    const auto before = memory.reads;
    constexpr std::array<unsigned, 14> sizes{0, 62, 52, 33, 10, 94, 26, 95, 32, 6, 26, 22, 2, 0};
    for (size_t type = 0; type < sizes.size(); ++type) {
        unsigned matches = 0;
        for (unsigned c = 0; c < 128; ++c) matches += classify(c, type);
        if (matches != sizes[type]) throw std::logic_error("ASCII class size");
    }
    if (!classify(0x100000041, 10) || !classify('\t', 12) || classify('\n', 12) ||
        !classify('\r', 9) || !classify(127, 3) || !classify('F', 11) || classify('g', 11) ||
        !classify('_', 8) || memory.reads != before)
        throw std::logic_error("wrong ASCII classification");
    for (auto c : {128u, 160u, 255u, 256u, 0x2003u, 0xd800u, 0xffffffffu})
        for (size_t type = 0; type < sizes.size(); ++type)
            if (classify(c, type)) throw std::logic_error("non-ASCII guest C class");
    if (memory.reads != before) throw std::logic_error("wide class accessed memory");
    rejects("unsupported_scoped_wide_class", [&] { classify(0xffffffff, 14); });
    rejects("unsupported_scoped_wide_class", [&] { classify('X', 14); });
    rejects("unsupported_scoped_wide_class", [&] { classify('X', 0x100000002); });
    rejects("unsupported_scoped_wide", [&] { scoped_wide("unknown", memory, {}); });
}
