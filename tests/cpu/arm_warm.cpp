// A chain makes one ExecuteThread call compile many actual guest starts.
#include "ps5/cpu.hpp"
#include <chrono>
#include <cstring>
#include <stdexcept>
#include <string_view>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

int main(int argc, char** argv) try {
    const std::string_view mode = argc > 1 ? argv[1] : "";
    constexpr uint64_t entry = 0x180000, first = entry + 4096;
    constexpr unsigned length = 8192;
    // Each 16-byte slot holds MOV EAX,imm32 / ADD EAX,EDI / JMP next.
    std::vector<uint8_t> bytes(length * 16, 0xcc);
    for (unsigned i = 0; i < length; ++i) {
        auto* b = bytes.data() + i * 16;
        b[0] = 0xb8;
        std::memcpy(b + 1, &i, 4);
        b[5] = 0x01; b[6] = 0xf8;
        if (i + 1 < length) { b[7] = 0xeb; b[8] = 7; }
    }
    if (mode == "stale") bytes[13] ^= 1;
    auto ref = unicorn(), trial = fexcore();
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(entry, 4096 + bytes.size(), 5);
        cpu->write(entry, std::array<uint8_t, 2>{0x90, 0xcc});
        cpu->write(first, bytes);
    }
    auto compare = [&](uint64_t pc, unsigned arg, unsigned expected) {
        Registers start{.rip=pc, .rdi=arg};
        auto run = [&](Engine& e) { return e.run(e.create(start), 3 * length + 1,
                                                 std::chrono::steady_clock::now() + 10s); };
        const auto a = run(*ref), b = run(*trial);
        if (a.reason != Reason::service || b.reason != a.reason || a.state.rip != b.state.rip ||
            a.state.rax != expected || b.state.rax != a.state.rax)
            throw std::runtime_error("warm differential");
    };
    compare(entry, 0, 0);
    trial->profile_frame(1);
    if (mode == "stale" || mode == "reject") return 0;
    if (mode == "rewrite") {
        for (auto* cpu : {ref.get(), trial.get()})
            cpu->write(first + 16 * (length-1) + 1, std::array<uint8_t,4>{42,0,0,0});
    }
    compare(first, 12, mode == "rewrite" ? 54 : length-1+12);
    trial->profile_frame(2);
} catch (const std::exception& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
