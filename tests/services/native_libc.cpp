#include "services/native_libc.hpp"

using namespace ps5;

namespace {
void require(bool condition) {
    if (!condition) throw std::runtime_error("native libc invariant failed");
}

void rejects(std::string_view reason, auto operation) {
    try {
        operation();
    } catch (const std::exception& error) {
        if (reason == error.what()) return;
        throw;
    }
    throw std::runtime_error("missing native libc stop");
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 16> bytes{};
    unsigned writes{};

    cpu::CopyResult read(uint64_t, std::span<uint8_t>) override {
        throw std::runtime_error("unexpected guest read");
    }
    cpu::CopyResult write(uint64_t addr, std::span<const uint8_t> src) override {
        ++writes;
        if (addr >= bytes.size() || src.size() > bytes.size() - addr)
            return cpu::CopyResult::protected_access;
        std::copy(src.begin(), src.end(), bytes.begin() + addr);
        return cpu::CopyResult::ok;
    }
};
}

int main() {
    constexpr uint64_t token = 0x100000100;
    Memory memory;
    services::NativeLibc libc, other;
    libc.preopen(token, {1, 0, 3, 4, 5, 6, 7});
    other.preopen(token, {});
    rejects("native_libc_invalid_token", [&] { libc.preopen(0, {}); });
    rejects("native_libc_invalid_token", [&] { libc.preopen(token, {}); });

    cpu::Registers stream{.rdi = token};
    auto tell = [&] { return libc.dispatch("Qazy8LmXTvw", memory, stream); };
    auto read = [&](uint64_t dst, uint64_t size, uint64_t count, uint64_t handle = token) {
        return libc.dispatch("lbB+UlZqVG0", memory,
                             {.rdi = dst, .rsi = size, .rdx = count, .rcx = handle});
    };
    require(!read(0, 0, UINT64_MAX, 0) && !read(0, UINT64_MAX, 0, 0));
    rejects("native_libc_fread_limit", [&] { read(1, UINT64_MAX, 2); });
    rejects("native_libc_fread_limit", [&] { read(1, 1, (1 << 20) + 1); });
    rejects("native_libc_invalid_destination", [&] { read(0, 1, 1); });
    rejects("native_libc_invalid_destination", [&] { read(UINT64_MAX - 1, 1, 3); });
    rejects("native_libc_invalid_stream", [&] { read(1, 1, 1, 0x100); });
    require(!tell() && !memory.writes);
    memory.bytes.fill(0xaa);
    const auto original = memory.bytes;
    rejects("native_libc_fread_write_denied", [&] { read(13, 2, 2); });
    require(memory.bytes == original && !tell());
    require(read(1, 2, 2) == 2 && tell() == 4);
    // Test every stop with a live stream and unread input.
    const auto before_traps = memory.bytes;
    const auto writes_before = memory.writes;
    static_assert(services::native_libc_nids.size() == 3 && services::native_libc_terminals.size() == 4);
    const auto trap = [&](std::string_view nid, std::string_view reason) {
        rejects(reason, [&] {
            libc.dispatch(nid, memory, {.rdi = token, .rsi = 1, .rdx = 1, .rcx = token});
        });
        require(tell() == 4 && memory.writes == writes_before && memory.bytes == before_traps);
    };
    trap("zr094EQ39Ww", "unsupported_libc_cxa_pure_virtual");
    trap("tyHd3P7oDrU", "unsupported_libc_exception_doraise");
    trap("XwLA5cTHjt4", "unsupported_libc_gxx_personality_v0");
    trap("lKEN2IebgJ0", "unsupported_libc_longjmp");
    trap("XXXXXXXXXXX", "unsupported_native_libc");
    require(read(5, 2, 2) == 1 && tell() == 7);
    require(read(8, 1, 1) == 0 && tell() == 7 && memory.writes == 3);
    auto expected = original;
    constexpr std::array<uint8_t, 7> contents{1, 0, 3, 4, 5, 6, 7};
    std::copy(contents.begin(), contents.end(), expected.begin() + 1);
    require(memory.bytes == expected);
    auto close = [&] { return libc.dispatch("uodLYyUip20", memory, stream); };
    require(close() == 0);
    rejects("native_libc_invalid_stream", tell);
    rejects("native_libc_invalid_stream", close);
    rejects("native_libc_invalid_stream", [&] { read(1, 1, 1); });
    rejects("native_libc_invalid_token", [&] { libc.preopen(token, {}); });
    require(other.dispatch("Qazy8LmXTvw", memory, stream) == 0);
    for (unsigned i = 1; i < 128; ++i) libc.preopen(i, {});
    rejects("native_libc_stream_limit", [&] { libc.preopen(128, {}); });
    require(memory.bytes == expected && memory.writes == 3);
}
