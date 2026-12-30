#include "services/scoped_resolver.hpp"

#include <cstring>

using namespace ps5;
namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped_resolver_test_failed");
}
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 4096> data{};
    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        if (address > data.size() || out.size() > data.size() - address) return cpu::CopyResult::unmapped;
        std::memcpy(out.data(), data.data() + address, out.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> in) override {
        if (address > data.size() || in.size() > data.size() - address) return cpu::CopyResult::unmapped;
        std::memcpy(data.data() + address, in.data(), in.size());
        return cpu::CopyResult::ok;
    }
};
}

int main() {
    constexpr std::array<std::string_view, 7> imports{
        "C4UgDHHPvdw", "kJlYH5uMAWI", "Nd91WaWmG2w", "RCCY01Xd+58",
        "J5i3hiLJMPk", "Apb4YDxKsRI", "AzqoBha7js4"};
    static_assert(imports == services::scoped_resolver_nids);
    const auto& [create, destroy, ntoa, records, status, aton, abort] = imports;
    Memory memory;
    memory.data.fill(0xa5);
    std::memcpy(memory.data.data() + 64, "test.invalid", 13);
    services::ScopedResolver resolver, other;
    auto call = [&](std::string_view nid, cpu::Registers r) {
        return resolver.dispatch(nid, memory, r, 8);
    };
    auto error = [&](std::string_view nid, cpu::Registers r, uint32_t code, uint32_t result = 0) {
        auto expected = memory.data;
        std::memcpy(expected.data() + 8, &code, sizeof(code));
        check(call(nid, r) == (result ? result : (0x80410100u | code)) && memory.data == expected);
    };
    auto completion = [&](uint32_t expected, uint32_t id = 1024) {
        auto bytes = memory.data;
        std::memcpy(bytes.data()+4092, &expected, sizeof(expected));
        check(!call(status, {.rdi=id, .rsi=4092}) && memory.data == bytes);
    };
    error(create, {.rdx=1}, 22);
    check(call(create, {.rdi=UINT64_MAX, .rsi=UINT64_MAX}) == 1024 && call(create, {}) == 1025);
    check(other.dispatch(destroy, memory, {.rdi=1024}, 8) == 0x80410109);
    check(!call(destroy, {.rdi=1024}));
    error(destroy, {.rdi=1024}, 9);
    error(ntoa, {.rdi=1024, .rsi=64, .rdx=128}, 9);
    error(status, {.rdi=1024, .rsi=128}, 9);
    error(abort, {.rdi=1024}, 9);
    error(aton, {.rdi=1024, .rsi=64, .rdx=128, .rcx=16}, 9);
    check(call(create, {}) == 1024);
    completion(0);
    error(status, {.rdi=1024}, 22);
    error(status, {.rdi=1024, .rsi=4093}, 14);
    error(status, {.rdi=1024, .rsi=UINT64_MAX}, 14);
    for (auto nid : {ntoa, records}) {
        error(nid, {.rdi=1024, .rdx=128}, 22);
        error(nid, {.rdi=1024, .rsi=64}, 22);
        memory.data.back() = 'x';
        error(nid, {.rdi=1024, .rsi=4095, .rdx=128}, 14);
        completion(0x8041010e);
        error(nid, {.rdi=1024, .rsi=512, .rdx=128}, 63);
        completion(0x8041013f);
        error(nid, {.rdi=1024, .rsi=64, .rdx=128}, 2, 0x804101e1);
    }
    error(ntoa, {.rdi=1024, .rsi=64, .rdx=128, .rcx=999999}, 22);
    error(ntoa, {.rdi=1024, .rsi=64, .rdx=128, .r8=UINT32_MAX}, 22);
    error(ntoa, {.rdi=1024, .rsi=64, .rdx=128, .r9=2}, 22);
    completion(0x804101e1); // argument errors do not replace a completed result
    completion(0, 1025);
    check(!call(ntoa, {.rdi=1024, .rsi=64, .rdx=128, .r9=1}));
    completion(0x804101e1);
    error(ntoa, {.rdi=1024, .rsi=64, .rdx=128, .rcx=1000000, .r9=0x10000}, 2, 0x804101e1);
    // Reverse lookup validates exactly four address bytes. A failed
    // preflight leaves the one-shot cancel and the caller's output intact.
    check(!call(abort, {.rdi=1024, .rsi=3}) && !call(abort, {.rdi=1024, .rsi=2}));
    error(aton, {.rdi=1024, .rsi=64, .rdx=128}, 22);
    error(aton, {.rdi=1024, .rsi=64, .rdx=128, .rcx=UINT32_MAX}, 22);
    error(aton, {.rdi=1024, .rsi=4093, .rdx=128, .rcx=16}, 14);
    error(aton, {.rdi=1024, .rsi=UINT64_MAX, .rdx=128, .rcx=16}, 14);
    completion(0x804101e1);
    const cpu::Registers reverse{.rdi=1024, .rsi=4092, .rdx=128, .rcx=16};
    error(aton, reverse, 4);
    completion(0x80410104);
    error(aton, reverse, 2, 0x804101e1);
    completion(0x804101e1);
    error(ntoa, {.rdi=1024, .rsi=64, .rdx=128}, 4);
    completion(0x80410104);
    check(!call(abort, {.rdi=1024}));
    error(ntoa, {.rdi=1024, .rsi=64, .rdx=128}, 2, 0x804101e1);
    try { call(abort, {.rdi=1024, .rsi=4}); check(false); }
    catch (const std::runtime_error& e) { check(std::string_view(e.what()) == "unsupported_resolver_abort_flags"); }
    completion(0x804101e1);
    check(!call(destroy, {.rdi=1024}) && !call(destroy, {.rdi=1025}));
    check(call(create, {}) == 1024);
    completion(0);
    check(!call(destroy, {.rdi=1024}));
}
