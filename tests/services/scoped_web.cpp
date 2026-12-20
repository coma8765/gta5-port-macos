#include "services/scoped_web.hpp"

#include <cstring>

using namespace ps5;
namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped_web_test_failed");
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 8192> data{};
    cpu::CopyResult read(uint64_t p, std::span<uint8_t> out) override {
        if (p > data.size() || out.size() > data.size() - p) return cpu::CopyResult::unmapped;
        std::memcpy(out.data(), data.data() + p, out.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t p, std::span<const uint8_t> in) override {
        if (p > data.size() || in.size() > data.size() - p) return cpu::CopyResult::unmapped;
        std::memcpy(data.data() + p, in.data(), in.size());
        return cpu::CopyResult::ok;
    }
};
}

int main() {
    constexpr std::array<std::string_view, 10> imports{
        "dgJBaeJnGpo", "K7RlrTkI-mw", "hdpVEUDFW3s", "0K1yQ6Lv-Yc",
        "A9cVMUtEp4Y", "Ik-KpLTlf7Q", "0gYjPTR-6cY", "4I8vEpuEhZ8", "3JCe3lCbQ8A", "YiBUtz-pGkc"};
    static_assert(imports == services::scoped_web_nids);
    const auto& [create, destroy, ssl_init, ssl_term, init, term, add, remove, init2, term2] = imports;
    constexpr uint32_t bad_id = 0x80431100, before = 0x80431001, bad_string = 0x804311fe;
    services::ScopedWeb web, other;
    Memory memory;
    auto call = [&](std::string_view nid, uint64_t a, uint64_t b = 0, uint64_t c = 0) {
        return web.dispatch(nid, memory, {.rdi = a, .rsi = b, .rdx = c}, 8);
    };
    std::memcpy(memory.data.data() + 32, "pool", 5);
    std::memcpy(memory.data.data() + 64, "agent", 6);
    std::memset(memory.data.data() + 256, 'x', 4096);
    check(call(term, 1) == before && call(add, 1) == before);
    check(call(create, 0, 0) == 0x80410116 && memory.data[8] == 22);
    check(call(create, 0, UINT32_MAX) == 0x80410116);
    check(call(create, UINT64_MAX, 1) == 0x8041010e && memory.data[8] == 14);
    check(call(create, 256, 1) == 0x8041013f && memory.data[8] == 63);
    const auto pool = call(create, 32, 4096);
    check(pool == 1 && memory.data[8] == 63);
    check(call(ssl_init, 0) == 0x80020016);
    check(call(init, pool, 1, 4096) == bad_id);
    const auto ssl = call(ssl_init, 1ULL << 32);
    check(ssl == 1 && call(init, 2, ssl, 4096) == bad_id);
    check(call(init2, pool, ssl) == 0x817b11fe);
    check(web.dispatch(init2, memory, {.rsi = 2, .rcx = 1}) == 0x8095f006);
    const auto h2 = web.dispatch(init2, memory, {.rdi = pool, .rsi = ssl, .rcx = 4});
    check(h2 == 1 && other.dispatch(term2, memory, {.rdi = h2}) == 0x817b1100);
    check(call(term2, h2) == 0 && call(term2, h2) == 0x817b1100);
    const auto context = call(init, pool | (1ULL << 32), ssl, 4096);
    check(context == 1 && call(add, 2, 64) == bad_id);
    check(call(add, context, UINT64_MAX) == bad_string && call(add, context, 256) == bad_string);
    const auto first = call(add, context, 64, 1);
    check(first == 2 && call(term, first) == bad_id && call(remove, context) == bad_id);
    check(other.dispatch(term, memory, {.rdi = context}) == before);
    check(other.dispatch(destroy, memory, {.rdi = pool}) == 0x80410109);
    check(other.dispatch(ssl_term, memory, {.rdi = ssl}) == 0x8095f006);
    const auto second = call(init, pool, ssl, 4096);
    check(second == 3 && call(add, second) == 4);
    check(call(term, context) == 0 && call(remove, first) == bad_id && call(add, context) == bad_id);
    check(call(remove, 4) == 0 && call(remove, 4) == bad_id);
    check(call(destroy, pool) == 0 && call(destroy, pool) == 0x80410109 && memory.data[8] == 9);
    check(call(create, 0, 1) == 2 && call(add, second) == bad_id);
    check(call(term, second) == 0 && call(term, second) == before);
    const auto third = call(init, 2, ssl, 4096);
    check(third == 5 && call(ssl_term, ssl) == 0 && call(ssl_term, ssl) == 0x8095f006);
    check(call(add, third) == bad_id && call(term, third) == 0);

    services::ScopedWeb full;
    auto bounded = [&](std::string_view nid, uint64_t a, uint64_t b = 0) {
        return full.dispatch(nid, memory, {.rdi = a, .rsi = b, .rdx = 1});
    };
    for (uint32_t i = 1; i <= 32; ++i) {
        check(bounded(create, 0, 1) == i && bounded(ssl_init, 1) == i);
        check(bounded(init, i, i) == i);
    }
    check(bounded(create, 0, 1) == 0x80410117 && bounded(ssl_init, 1) == 0x809517d5);
    check(bounded(init, 1, 1) == 0x80431022);
    for (uint32_t i = 33; i <= 160; ++i) check(bounded(add, 1) == i);
    check(bounded(add, 1) == 0x80431022 && bounded(term, 1) == 0 && bounded(add, 2) == 161);
}
