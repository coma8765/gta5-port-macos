#include "services/extra_libc.hpp"
#include <cstring>

using namespace ps5;
namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("extra libc assertion");
}
struct Memory : cpu::GuestMemory {
    std::array<uint8_t, 8192> bytes{};
    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        if (address >= bytes.size() || out.size() > bytes.size() - address) return cpu::CopyResult::unmapped;
        std::memcpy(out.data(), bytes.data() + address, out.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> in) override {
        if (address >= bytes.size() || in.size() > bytes.size() - address) return cpu::CopyResult::unmapped;
        std::memcpy(bytes.data() + address, in.data(), in.size());
        return cpu::CopyResult::ok;
    }
    template<class T> void put(size_t address, const T& data) {
        std::memcpy(bytes.data() + address, &data, sizeof(data));
    }
};
}

int main() {
    Memory m;
    auto call = [&](std::string_view id, cpu::Registers r) {
        return services::extra_libc(id, m, r, 320);
    };
    m.put(8, "ab");
    m.put(16, "ac");
    check(call("5TjaJwkLWxE", {.rdi=8, .rsi=16, .rdx=1}) == 0);
    check(call("5TjaJwkLWxE", {.rdi=8, .rsi=16, .rdx=2}) == 1);
    check(call("5TjaJwkLWxE", {}) == 0);
    m.put(32, "%d %s");
    m.put(64, std::array<uint64_t, 3>{48ull << 32, 0, 96});
    m.put(96, std::array<uint64_t, 2>{42, 8});
    auto before = m.bytes;
    check(call("GMpvxPFW924", {.rdi=32, .rsi=64}) == 5 && before == m.bytes);
    m.bytes[132] = 0xcc;
    check(call("rWSuTWY2JN0", {.rdi=128, .rsi=4, .rdx=32, .rcx=64}) == 5);
    check(!std::memcmp(&m.bytes[128], "42 ", 4) && m.bytes[132] == 0xcc);
    m.put(104, uint64_t{0});
    check(call("rWSuTWY2JN0", {.rdi=128, .rsi=4, .rdx=32, .rcx=64}) == UINT32_MAX);
    check(!m.bytes[128] && m.bytes[129] == '2');
    m.put(32, "%n");
    check(call("rWSuTWY2JN0", {.rdi=129, .rsi=4, .rdx=32, .rcx=64}) == UINT32_MAX);
    check(!m.bytes[129] && m.bytes[96] == 42);
    m.put(32, "%d%d%d%d%s");
    m.put(264, uint64_t{8});
    check(call("tcVi5SivF7Q", {.rsp=256, .rdi=128, .rsi=32, .rdx=1, .rcx=2, .r8=3, .r9=4}) == 6);
    check(!std::memcmp(&m.bytes[128], "1234ab", 7));
    before = m.bytes;
    try {
        (void)call("tcVi5SivF7Q", {.rsp=UINT64_MAX, .rdi=128, .rsi=32});
        check(false);
    } catch (const std::runtime_error& e) {
        check(std::string_view(e.what()) == "fallback_format_read_denied");
    }
    check(call("MpxhMh8QFro", {.rdi=8, .rsi=2, .rdx=3, .rcx=320}) == 3);
    check(call("MpxhMh8QFro", {.rdi=8, .rsi=2, .rdx=3, .rcx=321}) == 0);
    check(call("MpxhMh8QFro", {.rdi=8, .rsi=UINT64_MAX, .rdx=2, .rcx=320}) == 0);
    check(call("4wSze92BhLI", {.rdi=1, .rsi=8, .rdx=4097}) == 4097);
    check(call("4wSze92BhLI", {.rdi=2, .rsi=4096, .rdx=4097}) == 0xffffffff8002000eull);
    check(call("4wSze92BhLI", {.rdi=3, .rsi=8, .rdx=2}) == 0xffffffff80020009ull);
    check(before == m.bytes);
}
