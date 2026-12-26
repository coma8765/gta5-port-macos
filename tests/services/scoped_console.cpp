#include "services/scoped_console.hpp"

#include <algorithm>

using namespace ps5;
using namespace ps5::services;

namespace {
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 16384> bytes{};
    cpu::CopyResult read(uint64_t at, std::span<uint8_t> out) override {
        if (at >= bytes.size() || out.size() > bytes.size() - at) return cpu::CopyResult::unmapped;
        std::copy_n(bytes.data() + at, out.size(), out.data());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t, std::span<const uint8_t>) override {
        throw std::logic_error("unexpected console write");
    }
    void text(size_t at, std::u16string_view s) {
        for (char16_t c : s) {
            bytes.at(at++) = uint8_t(c);
            bytes.at(at++) = uint8_t(c >> 8);
        }
        bytes.at(at++) = 0;
        bytes.at(at) = 0;
    }
};

void check(bool ok) {
    if (!ok) throw std::logic_error("console mismatch");
}
void reject(std::string_view reason, auto fn) {
    try {
        fn();
    } catch (const std::runtime_error& e) {
        if (e.what() == reason) return;
        throw;
    }
    throw std::logic_error("unsupported console operation accepted");
}
}

int main() {
    static_assert(scoped_console_nids[0] == "OGVdXU3E-xg" && scoped_console_nids[1] == "MUjC4lbHrK4");
    Memory m;
    constexpr uint64_t stream = 12000, wide = 9001, ascii = 10000;
    auto print = [&](std::u16string_view format, cpu::Registers regs = {}) {
        m.text(1, format);
        regs.rdi = 1;
        return scoped_console(scoped_wprintf_nid, m, regs, stream);
    };
    m.text(wide, u"猫🙂");
    m.bytes[ascii] = 'A';
    m.bytes[ascii + 1] = 'B';
    check(print(u"") == 0 && print(u"猫🙂 %%\n") == 6);
    check(print(u"%ls %s %lc %c %p", {.rsi = wide, .rdx = ascii, .rcx = 0x100, .r8 = 'x', .r9 = 0xff}) == 13);
    check(print(u"%ls/%s") == 13);
    check(print(u"%d %i %u %x %X", {.rsi = 0x80000000, .rdx = UINT64_MAX, .rcx = UINT32_MAX,
                                    .r8 = 0xff, .r9 = 0xa}) == 30);
    check(print(u"%ld %llu %zx %p", {.rsi = 1ull << 63, .rdx = UINT64_MAX, .rcx = UINT64_MAX}) == 60);
    constexpr auto end = 16384;
    m.text(end - 6, u"hi");
    check(print(u"%ls", {.rsi = end - 6}) == 2);
    check(scoped_wprintf(m, {.rdi = end - 6}) == 2);
    check(print(std::u16string(4095, 'x')) == 4095);
    reject("scoped_wprintf_limit", [&] { print(std::u16string(4096, 'x')); });
    reject("scoped_wprintf_limit", [&] { print(std::u16string(4092, 'x') + u"%ls"); });
    for (auto fmt : {u"%", u"%n", u"%f", u"%lls", u"%zs", u"%08x", u"%*s", u"%.1ls", u"%lp"})
        reject("unsupported_wprintf_format", [&] { print(fmt); });
    reject("unsupported_wprintf_arguments", [&] { print(u"%d%d%d%d%d%d"); });
    reject("unsupported_wprintf_arguments", [&] { print(u"test", {.rax = 1}); });
    for (uint64_t bad : {uint64_t(end - 1), UINT64_MAX}) {
        reject("scoped_wprintf_read_denied", [&] { print(u"%ls", {.rsi = bad}); });
        reject("scoped_wprintf_read_denied", [&] { scoped_wprintf(m, {.rdi = bad}); });
    }
    reject("scoped_wprintf_read_denied", [&] { scoped_wprintf(m, {}); });
    m.bytes[ascii] = 0x80;
    reject("unsupported_wprintf_encoding", [&] { print(u"%s", {.rsi = ascii}); });
    for (char16_t bad : {char16_t(0xd800), char16_t(0xdc00)}) {
        m.text(wide, std::u16string(1, bad));
        reject("unsupported_wprintf_encoding", [&] { print(u"%ls", {.rsi = wide}); });
        reject("unsupported_wprintf_encoding", [&] { print(std::u16string(1, bad)); });
    }
    check(scoped_console(scoped_fflush_nid, m, {.rdi = stream}, stream) == 0);
    check(scoped_console(scoped_fflush_nid, m, {}, stream) == 0);
    for (auto bad : {uint64_t{1}, stream + 1, UINT64_MAX})
        reject("unsupported_fflush_stream", [&] { scoped_console(scoped_fflush_nid, m, {.rdi = bad}, stream); });
    check(scoped_console(scoped_fflush_nid, m, {}, 0) == 0);
    reject("unsupported_scoped_console", [&] { scoped_console("unknown", m, {}, stream); });
}
