#include "services/scoped_printf.hpp"

using namespace ps5;
using namespace ps5::services;

namespace {
struct Memory final : cpu::GuestMemory {
    std::string bytes;
    cpu::CopyResult read(uint64_t addr, std::span<uint8_t> out) override {
        if (!addr || addr > bytes.size() || out.size() != 1) return cpu::CopyResult::unmapped;
        out[0] = bytes[addr - 1];
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t, std::span<const uint8_t>) override {
        throw std::logic_error("unexpected printf write");
    }
};

void rejects(std::string_view reason, auto fn) {
    try {
        fn();
    } catch (const std::runtime_error& e) {
        if (e.what() == reason) return;
        throw;
    }
    throw std::logic_error("unexpected printf success");
}
}

int main() {
    static_assert(scoped_printf_nid == "hcuQgD53UxM");
    Memory memory;
    auto count = [&](std::string text, uint64_t first = 0, uint64_t second = 0) {
        memory.bytes = text + '\0';
        return scoped_printf(memory, {.rdi = 1, .rsi = first, .rdx = second});
    };
    if (count("") || count("%ld %ld %ld", 1ull << 63, UINT64_MAX) != 25 ||
        count("%d%u", 0x1ffffffff, UINT64_MAX) != 12 ||
        count("%lu%%", UINT64_MAX) != 21 || count("%p %p", 0, UINT64_MAX) != 18 ||
        count("%% %p %p\n", 15, 16) != 7 || count("%%%p", 0x1000) != 5 ||
        count(std::string(4095, 'a')) != 4095)
        throw std::logic_error("printf byte count");
    memory.bytes = std::string("%s:%s\0abc%\0", 11);
    if (scoped_printf(memory, {.rdi = 1, .rsi = 7, .rdx = 0}) != 11)
        throw std::logic_error("printf string length");
    rejects("scoped_printf_read_denied", [&] { count("%s", UINT64_MAX); });
    for (auto text : {"%", "%ls", "%n", "%08p", "%ll", "%p%p%p%p%p%p", "%1$p", "%lp"})
        rejects("unsupported_scoped_printf_format", [&] { count(text); });
    rejects("scoped_printf_unterminated", [&] { count(std::string(4096, 'a')); });
    memory.bytes = "abc";
    rejects("scoped_printf_read_denied", [&] { scoped_printf(memory, {.rdi = 1}); });
    rejects("scoped_printf_read_denied", [&] { scoped_printf(memory, {}); });
    rejects("unsupported_scoped_printf_arguments", [&] { scoped_printf(memory, {.rax = 1, .rdi = 1}); });
}
